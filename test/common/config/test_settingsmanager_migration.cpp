// SettingsManager 旧 QSettings → JSON 迁移单元测试
//
// 通过 INI 格式 QSettings 注入旧格式数据（并行 StringList，全部为字符串），
// 验证 readLegacyConnectionHistory() 的类型转换、条目校验和边界保护。
// 旧格式事实（源自 git 历史 8ebf055~1 的写入代码）：
//   - port/宽高等 int 存为 QString::number() 数字字符串
//   - bool 存为 "1" / "0"
//   - 时间为 Qt::ISODate 字符串
//   - 密码为 "ENC:" 前缀密文（PasswordCrypto，key=username）

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QRegularExpression>
#include <QtCore/QSettings>
#include <QtCore/QStandardPaths>
#include <QtCore/QStringList>
#include <QtCore/QTemporaryDir>
#include <QtCore/QVariant>
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

#include "common/config/AppPaths.h"
#include "common/config/ConnectionHistory.h"
#include "common/config/LocalAccessCode.h"
#include "common/config/ProfileMigration.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/config/SettingsManager.h"
#include "common/crypto/PasswordCrypto.h"

namespace {
const auto ValidCode = QStringLiteral("abcd2345efgh");
const auto OtherCode = QStringLiteral("mnpq6789rstw");
const auto BackupName = QStringLiteral("config.before-import-20261218-181501-0123abcdef.json");
const auto DoneName = QStringLiteral("profile-migration-v2.done");

bool writeFile(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush();
}

QByteArray readFile(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}
} // namespace

class SettingsManagerMigrationTest : public QObject
{
    Q_OBJECT

private slots:
    void init();

    // 核心回归：类型转换必须保留真实值（非默认值）
    void testPortSurvivesMigration();
    void testIntFieldsSurviveMigration();
    void testBoolFieldsSurviveMigration();

    // 校验语义：非法条目剔除
    void testInvalidPortEntrySkipped();
    void testPortAboveRangeSkipped();
    void testInvalidTimeEntrySkipped();

    // 边界保护：并行列表长度不一致不崩溃
    void testShortPortsListDoesNotCrash();
    void testMissingOptionalListsUseDefaults();

    // 字符串字段与密码
    void testPasswordDecryptedAndReencrypted();
    void testHostnameFallbackToHost();
    void testLegacyRemotePasswordAndExplicitSwitch();
    void testMalformedLegacySettingsRejected();
    void testObsoleteLegacyPasswordReplaced();
    void testAccessCodeGenerationAndRestart();
    void testAccessCodeLimits();
    void testUnusableLocalRecordReplaced();
#ifdef Q_OS_WIN
    void testConfirmationWhileRecordIsBusy();
#endif
    void testRememberedAccessCodesAreBoundToEndpoint();
    void testInvalidHistoryCodesAreForgotten();
    void testUnreadableAccessCodeSurvivesUnrelatedUpdates();
    void testJsonHistoryMigration();
    void testDamagedSettingsAreNotOverwritten();
    void testLegacySettingsReadFailure();
    void testLegacyCredentialConversionFailure();
    void testRemoteAccessChangedOnlyAfterCommit();
    void testInitializationIsIdempotent();
    void testProfileMigration();
    void testProfileHistoryAndTrustAfterRestart();
    void testProfileMigrationPreflightAndResume();
    void testProfileMigrationRejectsLinks();
    void testProfileMigrationEmptyAndSameDirectory();
#ifdef Q_OS_WIN
    void testProfileMigrationWindowsRecords();
#endif
    void testImportAllowlistAndBackup();
    void testImportCodesAndInvalidInput();

private:
    /// 向 INI QSettings 写入一条完整的旧格式记录
    void writeLegacyEntry(QSettings &s,
                          const QString &host, const QString &port,
                          const QString &time = QStringLiteral("2025-06-01T10:00:00"),
                          const QString &hostname = QString());

    QTemporaryDir m_dir;
    QString m_iniPath;
};

void SettingsManagerMigrationTest::init()
{
    QStandardPaths::setTestModeEnabled(true);
    QVERIFY(m_dir.isValid());
    // 每个测试函数用独立 INI 文件，避免 QSettings 同路径缓存干扰
    m_iniPath = m_dir.filePath(QStringLiteral("legacy_%1.ini")
                                   .arg(QLatin1String(QTest::currentTestFunction())));
}

void SettingsManagerMigrationTest::testProfileMigration()
{
    using ProfileMigration::Result;
    QTemporaryDir old, current;
    QVERIFY(old.isValid() && current.isValid());
    const auto config = QByteArrayLiteral(R"({"ConnectionHistory":[{"host":"test","port":5921}],"UI":{"theme":"dark"}})");
    QVERIFY(writeFile(old.filePath("config.json"), config));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path(), [](const QString&) { return false; }),
             Result::Unsafe);
    QVERIFY(!QFileInfo::exists(current.filePath("config.json")));
    QVERIFY(!QFileInfo::exists(current.filePath(DoneName)));
    QVERIFY(writeFile(old.filePath(BackupName), "{}"));
    QVERIFY(writeFile(old.filePath("config.before-import-personal.json"), "unrelated"));
    QVERIFY(writeFile(old.filePath("unknown.pin"), "unrelated"));
    QVERIFY(writeFile(old.filePath("UltraDesktop.exe"), "unrelated"));
    QVERIFY(writeFile(current.filePath("user-migration.done"), "1\n"));
    QVERIFY(QDir(old.path()).mkdir("logs"));
    const QStringList logs{"logs/service-update.log", "logs/service-update.log.1", "logs/UltraDesktop.log"};
    for (const auto& log : logs) QVERIFY(writeFile(old.filePath(log), "log entry"));
    QVERIFY(writeFile(old.filePath("logs/personal.log"), "unrelated"));
#ifndef Q_OS_WIN
    QVERIFY(writeFile(old.filePath("identity.bin"), "unrelated"));
    QVERIFY(writeFile(old.filePath("access-code.bin"), "unrelated"));
#endif
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Success);
    QCOMPARE(readFile(current.filePath("config.json")), config);
    QCOMPARE(readFile(old.filePath("config.json")), config);
    QCOMPARE(readFile(current.filePath(BackupName)), QByteArray("{}"));
    QCOMPARE(readFile(current.filePath("user-migration.done")), QByteArray("1\n"));
    QVERIFY(QFileInfo::exists(current.filePath(DoneName)));
    QVERIFY(!QFileInfo::exists(current.filePath("config.before-import-personal.json")));
    QVERIFY(!QFileInfo::exists(current.filePath("unknown.pin")));
    QVERIFY(!QFileInfo::exists(current.filePath("UltraDesktop.exe")));
    QVERIFY(!QFileInfo::exists(current.filePath("logs/personal.log")));
#ifdef Q_OS_WIN
    for (const auto& log : logs) QCOMPARE(readFile(current.filePath(log)), QByteArray("log entry"));
#else
    QVERIFY(!QFileInfo::exists(current.filePath("logs")));
    QVERIFY(!QFileInfo::exists(current.filePath("identity.bin")));
    QVERIFY(!QFileInfo::exists(current.filePath("access-code.bin")));
#endif
    // Changes and deliberate deletions in the new profile must survive restarts.
    QVERIFY(writeFile(current.filePath("config.json"), "{}"));
    QVERIFY(QFile::remove(current.filePath(BackupName)));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Success);
    QCOMPARE(readFile(current.filePath("config.json")), QByteArray("{}"));
    QVERIFY(!QFileInfo::exists(current.filePath(BackupName)));
    QVERIFY(QFileInfo::exists(old.filePath(BackupName)));
}

void SettingsManagerMigrationTest::testProfileHistoryAndTrustAfterRestart()
{
    QTemporaryDir old, current;
    QVERIFY(old.isValid() && current.isValid());
    const auto previous = old.filePath("config.json");
    const auto destination = current.filePath("config.json");
    ConnectionHistory history;
    history.load({QJsonObject{{"host", "example.invalid"}, {"port", 6000}, {"password", ValidCode}}});
    const auto entries = history.saveChecked();
    QVERIFY(entries && entries->size() == 1);
    {
        SettingsManager settings(previous);
        QVERIFY(settings.load());
        QVERIFY(settings.initializeAccessCode());
        settings.setInt("Server/listenPort", 6001);
        settings.setValue("trusted_certs", QVariantMap{{"example.invalid:6000", "fixture-certificate"}});
        settings.setConnectionHistory(*entries);
        QVERIFY(settings.save());
    }
    const auto original = readFile(previous);
    QVERIFY(!original.isEmpty() && !original.contains(ValidCode.toUtf8()));
    SettingsManager source(previous);
    QVERIFY(source.load() && source.accessCode());
    for (int start = 0; start < 2; ++start) {
        QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), ProfileMigration::Result::Success);
        SettingsManager settings(destination);
        QVERIFY(settings.load() && settings.initializeAccessCode());
        QVERIFY(settings.accessCode() == source.accessCode());
        QCOMPARE(settings.getInt("Server/listenPort"), 6001);
        QCOMPARE(settings.trustedCertificatePem("example.invalid:6000").toString(), QStringLiteral("fixture-certificate"));
        ConnectionHistory recovered;
        recovered.load(settings.connectionHistory());
        QCOMPARE(recovered.entries().size(), 1);
        QVERIFY(recovered.entries().first().params.accessCode == ValidCode);
    }
    QCOMPARE(readFile(previous), original);
}

void SettingsManagerMigrationTest::testProfileMigrationPreflightAndResume()
{
    using ProfileMigration::Result;
    QTemporaryDir old, current;
    QVERIFY(old.isValid() && current.isValid());
    QVERIFY(writeFile(old.filePath("config.json"), "{}"));
    QVERIFY(writeFile(old.filePath(BackupName), "{}"));
    QVERIFY(writeFile(current.filePath(BackupName), R"({"active":true})"));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Conflict);
    QCOMPARE(readFile(current.filePath(BackupName)), QByteArray(R"({"active":true})"));
    QVERIFY(!QFileInfo::exists(current.filePath("config.json")));
    QVERIFY(!QFileInfo::exists(current.filePath(DoneName)));

    QVERIFY(QFile::remove(current.filePath(BackupName)));
    QVERIFY(writeFile(old.filePath("config.json"), "broken"));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Failed);
    QVERIFY(!QFileInfo::exists(current.filePath(BackupName)));
    QVERIFY(!QFileInfo::exists(current.filePath(DoneName)));

    QVERIFY(writeFile(old.filePath("config.json"), "{}"));
    QVERIFY(writeFile(current.filePath("config.json"), R"({"Server":{"listenPort":6000}})"));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Conflict);
    QCOMPARE(readFile(current.filePath("config.json")), QByteArray(R"({"Server":{"listenPort":6000}})"));
    // Simulate a prior interruption after an equivalent file was committed.
    QVERIFY(writeFile(current.filePath("config.json"), "{ }\n"));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Success);
    QCOMPARE(readFile(current.filePath("config.json")), QByteArray("{ }\n"));
    QCOMPARE(readFile(current.filePath(BackupName)), QByteArray("{}"));
    QVERIFY(QFileInfo::exists(current.filePath(DoneName)));
}

void SettingsManagerMigrationTest::testProfileMigrationRejectsLinks()
{
    using ProfileMigration::Result;
    QTemporaryDir old, current;
    QVERIFY(old.isValid() && current.isValid());
    const auto neighbor = old.filePath("unrelated.json");
    QVERIFY(writeFile(neighbor, "{}"));
    const auto createLink = [&neighbor](const QString& name) {
#ifdef Q_OS_WIN
        return CreateHardLinkW(QDir::toNativeSeparators(name).toStdWString().c_str(),
                               QDir::toNativeSeparators(neighbor).toStdWString().c_str(), nullptr) != FALSE;
#else
        return QFile::link(neighbor, name);
#endif
    };
    QVERIFY(createLink(old.filePath("config.json")));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Unsafe);
    QVERIFY(!QFileInfo::exists(current.filePath("config.json")));
    QVERIFY(QFile::remove(old.filePath("config.json")));
    QVERIFY(writeFile(old.filePath("config.json"), "{}"));
    QVERIFY(createLink(current.filePath("config.json")));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Unsafe);
    QVERIFY(QFile::remove(current.filePath("config.json")));
    QVERIFY(createLink(current.filePath(DoneName)));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Unsafe);
    QCOMPARE(readFile(neighbor), QByteArray("{}"));
    QVERIFY(!QFileInfo::exists(current.filePath("config.json")));
}

void SettingsManagerMigrationTest::testProfileMigrationEmptyAndSameDirectory()
{
    using ProfileMigration::Result;
    QTemporaryDir current;
    QVERIFY(current.isValid());
    QVERIFY(writeFile(current.filePath("config.json"), "{}"));
    QCOMPARE(ProfileMigration::migrate(current.path() + "/.", current.path()), Result::Success);
    QVERIFY(!QFileInfo::exists(current.filePath(DoneName)));
    const auto missing = current.filePath("absent");
#ifdef Q_OS_WIN
    // A pre-MSI profile may already be the destination, with no
    // installation-relative source. Keep its existing records in place.
    const auto code = PasswordCrypto::seal(LocalAccessCode::Purpose, QStringLiteral("A") + ValidCode).toLatin1();
    const auto pin = current.filePath(QString(64, 'b') + ".pin");
    QVERIFY(!code.isEmpty());
    QVERIFY(writeFile(current.filePath("access-code.bin"), code));
    QVERIFY(writeFile(current.filePath("identity.bin"), "unchanged identity"));
    QVERIFY(writeFile(pin, QByteArray(32, 'p')));
#endif
    for (int start = 0; start < 2; ++start) {
        QCOMPARE(ProfileMigration::migrate(missing, current.path(), [](const QString& path) {
            return AppPaths::safeChain(path) && !QFileInfo::exists(path);
        }), Result::Success);
#ifdef Q_OS_WIN
        QVERIFY(readFile(current.filePath("access-code.bin")) == code);
        QVERIFY(LocalAccessCode::readRecord({}, current.filePath("access-code.bin")).record == "A" + ValidCode);
        QCOMPARE(readFile(current.filePath("identity.bin")), QByteArray("unchanged identity"));
        QCOMPARE(readFile(pin), QByteArray(32, 'p'));
#endif
        QVERIFY(QFileInfo::exists(current.filePath(DoneName)));
    }
    QVERIFY(!QFileInfo::exists(missing));
    QCOMPARE(readFile(current.filePath("config.json")), QByteArray("{}"));
}

#ifdef Q_OS_WIN
void SettingsManagerMigrationTest::testProfileMigrationWindowsRecords()
{
    using ProfileMigration::Result;
    QTemporaryDir old, current;
    QVERIFY(old.isValid() && current.isValid());
    const auto sealed = [](const QString& code) {
        return PasswordCrypto::seal(LocalAccessCode::Purpose, QStringLiteral("A") + code).toLatin1();
    };
    const auto code = old.filePath("access-code.bin");
    const auto destination = current.filePath("access-code.bin");
    const auto pin = QString(64, 'a') + ".pin";
    QVERIFY(QDir(old.path()).mkdir("logs"));
    QVERIFY(QDir(current.path()).mkdir("logs"));
    QVERIFY(writeFile(old.filePath("logs/UltraDesktop.log"), "old log"));
    QVERIFY(writeFile(current.filePath("logs/UltraDesktop.log"), "current log"));
    QVERIFY(writeFile(old.filePath("config.json"), "{}"));
    QVERIFY(writeFile(code, "broken"));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Failed);
    QVERIFY(writeFile(code, sealed(ValidCode)));
    QVERIFY(writeFile(old.filePath("identity.bin"), "broken"));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Failed);
    QVERIFY(QFile::remove(old.filePath("identity.bin")));
    QVERIFY(writeFile(old.filePath(pin), "broken"));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Failed);
    QVERIFY(writeFile(old.filePath(pin), QByteArray(32, 'x')));
    QVERIFY(writeFile(destination, sealed(OtherCode)));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Conflict);
    QVERIFY(!QFileInfo::exists(current.filePath("config.json")));
    QVERIFY(!QFileInfo::exists(current.filePath(DoneName)));
    const auto equivalent = sealed(ValidCode);
    QVERIFY(!equivalent.isEmpty() && equivalent != readFile(code));
    QVERIFY(writeFile(destination, equivalent));
    QCOMPARE(ProfileMigration::migrate(old.path(), current.path()), Result::Success);
    QCOMPARE(readFile(destination), equivalent);
    QCOMPARE(readFile(current.filePath(pin)), QByteArray(32, 'x'));
    QCOMPARE(readFile(current.filePath("logs/UltraDesktop.log")), QByteArray("current log"));
    QCOMPARE(readFile(old.filePath("logs/UltraDesktop.log")), QByteArray("old log"));
}
#endif

void SettingsManagerMigrationTest::testImportAllowlistAndBackup()
{
    SettingsManager current(m_iniPath);
    QVERIFY(current.load());
    QVERIFY(current.initializeAccessCode());
    const auto local = current.accessCode();
    QVERIFY(local);
    current.setInt("Server/listenPort", 6000);
    current.setString("Server/tlsKeyPem", "keep-private");
    current.setValue("trusted_certs", QVariantMap{{"host:6100", "keep-trust"}});
    current.setConnectionHistory({QJsonObject{{"host", "HOST"}, {"port", 6100}, {"hostname", "current"}}});
    QVERIFY(current.save());
    QFile before(m_iniPath);
    QVERIFY(before.open(QIODevice::ReadOnly));
    const auto previous = before.readAll();
    before.close();

    const QJsonObject candidate{
        {"UI", QJsonObject{{"theme", "light"}, {"closeToTray", true}}},
        {"General", QJsonObject{{"language", "en_US"}, {"startWithSystem", true}}},
        {"Server", QJsonObject{{"listenPort", 7000}, {"accessCode", "do-not-copy"},
                               {"tlsKeyPem", "do-not-copy"}, {"unattended", true}}},
        {"trusted_certs", QJsonObject{{"host:6100", "do-not-copy"}}},
        {"ConnectionHistory", QJsonArray{
             QJsonObject{{"host", "host"}, {"port", 6100}, {"hostname", "override"}},
             QJsonObject{{"host", "new"}, {"port", 6200}, {"password", ValidCode}, {"extra", "do-not-copy"},
                         {"hostname", "<img src='untrusted'>"}, {"colorDepth", -1}},
             QJsonObject{{"host", "bad"}, {"port", 0}}}}
    };
    QFile source(m_iniPath + ".json");
    QVERIFY(source.open(QIODevice::WriteOnly));
    QVERIFY(source.write(QJsonDocument(candidate).toJson()) > 0);
    source.close();
    const auto result = current.importConfig(source.fileName(), {});
    QVERIFY(result);
    QCOMPARE(result->added, 1);
    QCOMPARE(result->skipped, 2);
    QCOMPARE(result->codes, 0);
    QFile backup(result->backup);
    QVERIFY(backup.open(QIODevice::ReadOnly));
    QCOMPARE(backup.readAll(), previous);
    QVERIFY(current.load());
    QVERIFY(current.accessCode() == local);
    QCOMPARE(current.getInt("Server/listenPort"), 6000);
    QCOMPARE(current.getString("Server/tlsKeyPem"), QStringLiteral("keep-private"));
    QCOMPARE(current.trustedCertificatePem("host:6100").toString(), QStringLiteral("keep-trust"));
    QVERIFY(!current.value("Server/unattended").isValid());
    QVERIFY(!current.getBool("General/startWithSystem"));
    QCOMPARE(current.getString("General/language"), QStringLiteral("en_US"));
    QCOMPARE(current.getString("UI/theme"), QStringLiteral("light"));
    QVERIFY(current.getBool("UI/closeToTray"));
    const auto entries = current.connectionHistory();
    QCOMPARE(entries.size(), 2);
    QCOMPARE(entries.first().toObject().value("hostname").toString(), QStringLiteral("current"));
    QCOMPARE(entries.last().toObject().value("hostname").toString(), QStringLiteral("new"));
    QCOMPARE(entries.last().toObject().value("colorDepth").toInt(), 32);
    QVERIFY(!entries.last().toObject().value("rememberAccessCode").toBool());
    QVERIFY(!entries.last().toObject().contains("password"));
    QVERIFY(!entries.last().toObject().contains("extra"));
    const auto again = current.importConfig(source.fileName(), {});
    QVERIFY(again && again->backup.isEmpty() && !again->added);
    // An external save while the import dialog is open must not be overwritten.
    SettingsManager other(m_iniPath);
    QVERIFY(other.load());
    other.setInt("Server/listenPort", 6800);
    QVERIFY(other.save());
    QVERIFY(!current.importConfig(source.fileName(), {false, false, false, true}));
    QVERIFY(current.load());
    QCOMPARE(current.getInt("Server/listenPort"), 6800);
}

void SettingsManagerMigrationTest::testImportCodesAndInvalidInput()
{
    SettingsManager current(m_iniPath);
    QVERIFY(current.load());
    QVERIFY(current.initializeAccessCode());
    const auto local = current.accessCode();
    QFile source(m_iniPath + ".json");
    QJsonObject candidate{
        {"UI", QJsonObject{{"theme", "light"}}},
        {"Server", QJsonObject{{"listenPort", 6100}}},
        {"ConnectionHistory", QJsonArray{
             QJsonObject{{"host", "one"}, {"password", ValidCode}},
             QJsonObject{{"host", "two"}, {"password", "ABCDEF234567"}},
             QJsonObject{{"host", "three"}, {"accessCode", "broken"}, {"rememberAccessCode", true}}}}
    };
    const auto write = [&](const QByteArray& bytes) {
        QVERIFY(source.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(source.write(bytes), bytes.size());
        source.close();
    };
    const SettingsManager::ImportOptions selected{true, true, false, true};
    write(QJsonDocument(candidate).toJson());
    const auto result = current.importConfig(source.fileName(), selected);
    QVERIFY(result && result->codes == 1 && result->added == 3);
    QVERIFY(current.load());
    QVERIFY(current.accessCode() == local);
    QCOMPARE(current.getInt("Server/listenPort"), 6100);
    QVERIFY(current.getString("UI/theme").isEmpty());
    const auto entries = current.connectionHistory();
    QVERIFY(!QJsonDocument(entries).toJson().contains(ValidCode.toUtf8()));
    ConnectionHistory decoded;
    decoded.load(entries);
    QVERIFY(decoded.entries().first().params.accessCode == ValidCode);
    QVERIFY(!entries.at(1).toObject().contains("accessCode"));
    QVERIFY(!entries.at(2).toObject().contains("accessCode"));
    write("not JSON");
    QVERIFY(!current.importConfig(source.fileName(), selected));
    QVERIFY(!current.importConfig(m_iniPath, selected));
    candidate.insert("Server", QJsonObject{{"listenPort", 65536}});
    write(QJsonDocument(candidate).toJson());
    QVERIFY(!current.importConfig(source.fileName(), selected));
    QVERIFY(current.load());
    QCOMPARE(current.connectionHistory(), entries);
    QCOMPARE(current.getInt("Server/listenPort"), 6100);
}

void SettingsManagerMigrationTest::writeLegacyEntry(QSettings &s,
                                                    const QString &host, const QString &port,
                                                    const QString &time,
                                                    const QString &hostname)
{
    s.beginGroup("ConnectionHistory");
    auto appendTo = [&s](const char *key, const QString &v) {
        QStringList list = s.value(QLatin1String(key)).toStringList();
        list.append(v);
        s.setValue(QLatin1String(key), list);
    };
    appendTo("hosts", host);
    appendTo("hostnames", hostname.isEmpty() ? host : hostname);
    appendTo("ports", port);
    appendTo("times", time);
    appendTo("usernames", QStringLiteral("admin"));
    appendTo("passwords", QString());
    appendTo("fullScreens", QStringLiteral("1"));
    appendTo("windowWidths", QStringLiteral("2560"));
    appendTo("windowHeights", QStringLiteral("1440"));
    appendTo("colorDepths", QStringLiteral("24"));
    appendTo("imageQualities", QStringLiteral("70"));
    appendTo("viewOnlys", QStringLiteral("1"));
    appendTo("shareClipboards", QStringLiteral("0"));
    appendTo("showCursors", QStringLiteral("0"));
    appendTo("connectionTimeouts", QStringLiteral("15000"));
    appendTo("autoReconnects", QStringLiteral("1"));
    appendTo("reconnectIntervals", QStringLiteral("8000"));
    s.endGroup();
    s.sync();
}

// ============================================================
// 核心回归：非默认值必须存活
// ============================================================

void SettingsManagerMigrationTest::testPortSurvivesMigration()
{
    QSettings legacy(m_iniPath, QSettings::IniFormat);
    writeLegacyEntry(legacy, QStringLiteral("192.168.1.10"), QStringLiteral("5900"));

    const QJsonArray result = SettingsManager::readLegacyConnectionHistory(legacy);

    QCOMPARE(result.size(), 1);
    const QJsonObject entry = result.at(0).toObject();
    QCOMPARE(entry.value("host").toString(), QStringLiteral("192.168.1.10"));
    // 关键断言：真实端口 5900 必须存活，不能被默认值 5921 覆盖
    QCOMPARE(entry.value("port").toInt(), 5900);
}

void SettingsManagerMigrationTest::testIntFieldsSurviveMigration()
{
    QSettings legacy(m_iniPath, QSettings::IniFormat);
    writeLegacyEntry(legacy, QStringLiteral("10.0.0.1"), QStringLiteral("5901"));

    const QJsonArray result = SettingsManager::readLegacyConnectionHistory(legacy);

    QCOMPARE(result.size(), 1);
    const QJsonObject entry = result.at(0).toObject();
    QCOMPARE(entry.value("windowWidth").toInt(),      2560);
    QCOMPARE(entry.value("windowHeight").toInt(),     1440);
    QCOMPARE(entry.value("colorDepth").toInt(),       24);
    QCOMPARE(entry.value("imageQuality").toInt(),     70);
    QCOMPARE(entry.value("connectionTimeout").toInt(), 15000);
    QCOMPARE(entry.value("reconnectInterval").toInt(), 8000);
}

void SettingsManagerMigrationTest::testBoolFieldsSurviveMigration()
{
    QSettings legacy(m_iniPath, QSettings::IniFormat);
    writeLegacyEntry(legacy, QStringLiteral("10.0.0.2"), QStringLiteral("5902"));

    const QJsonArray result = SettingsManager::readLegacyConnectionHistory(legacy);

    QCOMPARE(result.size(), 1);
    const QJsonObject entry = result.at(0).toObject();
    // 旧数据："1" → true，"0" → false；load() 默认值为 false/false/true/true/false，
    // 测试数据故意全部取反以暴露"回落默认值"的回归
    QCOMPARE(entry.value("fullScreen").toBool(),     true);
    QCOMPARE(entry.value("viewOnly").toBool(),       true);
    QCOMPARE(entry.value("shareClipboard").toBool(), false);
    QCOMPARE(entry.value("showCursor").toBool(),     false);
    QCOMPARE(entry.value("autoReconnect").toBool(),  true);
}

// ============================================================
// 校验语义
// ============================================================

void SettingsManagerMigrationTest::testInvalidPortEntrySkipped()
{
    QSettings legacy(m_iniPath, QSettings::IniFormat);
    writeLegacyEntry(legacy, QStringLiteral("bad.example"), QStringLiteral("not_a_number"));
    writeLegacyEntry(legacy, QStringLiteral("good.example"), QStringLiteral("5921"));

    const QJsonArray result = SettingsManager::readLegacyConnectionHistory(legacy);

    QCOMPARE(result.size(), 1);
    QCOMPARE(result.at(0).toObject().value("host").toString(),
             QStringLiteral("good.example"));
}

void SettingsManagerMigrationTest::testPortAboveRangeSkipped()
{
    QSettings legacy(m_iniPath, QSettings::IniFormat);
    writeLegacyEntry(legacy, QStringLiteral("overflow.example"), QStringLiteral("99999"));

    const QJsonArray result = SettingsManager::readLegacyConnectionHistory(legacy);

    QCOMPARE(result.size(), 0);
}

void SettingsManagerMigrationTest::testInvalidTimeEntrySkipped()
{
    QSettings legacy(m_iniPath, QSettings::IniFormat);
    writeLegacyEntry(legacy, QStringLiteral("badtime.example"), QStringLiteral("5921"),
                     QStringLiteral("not-a-date"));

    const QJsonArray result = SettingsManager::readLegacyConnectionHistory(legacy);

    QCOMPARE(result.size(), 0);
}

// ============================================================
// 边界保护
// ============================================================

void SettingsManagerMigrationTest::testShortPortsListDoesNotCrash()
{
    QSettings legacy(m_iniPath, QSettings::IniFormat);
    legacy.beginGroup("ConnectionHistory");
    // hosts 有 2 条，ports 只有 1 条（模拟部分写入损坏）
    legacy.setValue("hosts", QStringList{QStringLiteral("a.example"), QStringLiteral("b.example")});
    legacy.setValue("ports", QStringList{QStringLiteral("5921")});
    legacy.setValue("times", QStringList{QStringLiteral("2025-06-01T10:00:00"),
                                         QStringLiteral("2025-06-01T11:00:00")});
    legacy.endGroup();
    legacy.sync();

    // 不崩溃，且缺 port 的第二条被安全剔除
    const QJsonArray result = SettingsManager::readLegacyConnectionHistory(legacy);
    QCOMPARE(result.size(), 1);
    QCOMPARE(result.at(0).toObject().value("host").toString(), QStringLiteral("a.example"));
}

void SettingsManagerMigrationTest::testMissingOptionalListsUseDefaults()
{
    QSettings legacy(m_iniPath, QSettings::IniFormat);
    legacy.beginGroup("ConnectionHistory");
    // 仅必需字段，全部可选列表缺失
    legacy.setValue("hosts", QStringList{QStringLiteral("minimal.example")});
    legacy.setValue("ports", QStringList{QStringLiteral("5930")});
    legacy.setValue("times", QStringList{QStringLiteral("2025-06-01T10:00:00")});
    legacy.endGroup();
    legacy.sync();

    const QJsonArray result = SettingsManager::readLegacyConnectionHistory(legacy);

    QCOMPARE(result.size(), 1);
    const QJsonObject entry = result.at(0).toObject();
    QCOMPARE(entry.value("port").toInt(), 5930);
    // 缺失的可选字段回落到 ConnectionHistory::load() 的默认值
    QCOMPARE(entry.value("windowWidth").toInt(),    1600);
    QCOMPARE(entry.value("windowHeight").toInt(),   900);
    QCOMPARE(entry.value("shareClipboard").toBool(), true);
    QCOMPARE(entry.value("showCursor").toBool(),     true);
    QCOMPARE(entry.value("fullScreen").toBool(),     false);
}

// ============================================================
// 字符串字段与密码
// ============================================================

void SettingsManagerMigrationTest::testPasswordDecryptedAndReencrypted()
{
    const QString username = QStringLiteral("admin");
    const QString plainPassword = ValidCode;
    const QString encStored = QLatin1String("ENC:")
                              + PasswordCrypto::encrypt(username, plainPassword);

    QSettings legacy(m_iniPath, QSettings::IniFormat);
    legacy.beginGroup("ConnectionHistory");
    legacy.setValue("hosts", QStringList{QStringLiteral("secure.example")});
    legacy.setValue("ports", QStringList{QStringLiteral("5921")});
    legacy.setValue("times", QStringList{QStringLiteral("2025-06-01T10:00:00")});
    legacy.setValue("usernames", QStringList{username});
    legacy.setValue("passwords", QStringList{encStored});
    legacy.endGroup();
    legacy.sync();

    const QJsonArray result = SettingsManager::readLegacyConnectionHistory(legacy);

    QCOMPARE(result.size(), 1);
    const auto migrated = result.at(0).toObject();
    QVERIFY(!migrated.contains("username") && !migrated.contains("password"));
    QVERIFY(migrated.value("rememberAccessCode").toBool());
    QVERIFY(!migrated.value("accessCode").toString().isEmpty());
    QVERIFY(migrated.value("accessCode").toString() != plainPassword);
    ConnectionHistory saved;
    saved.load(result);
    QCOMPARE(saved.entries().first().params.accessCode, plainPassword);
}

void SettingsManagerMigrationTest::testHostnameFallbackToHost()
{
    QSettings legacy(m_iniPath, QSettings::IniFormat);
    legacy.beginGroup("ConnectionHistory");
    legacy.setValue("hosts", QStringList{QStringLiteral("192.168.1.20")});
    legacy.setValue("ports", QStringList{QStringLiteral("5921")});
    legacy.setValue("times", QStringList{QStringLiteral("2025-06-01T10:00:00")});
    legacy.setValue("hostnames", QStringList{QString()});   // 空 hostname
    legacy.endGroup();
    legacy.sync();

    const QJsonArray result = SettingsManager::readLegacyConnectionHistory(legacy);

    QCOMPARE(result.size(), 1);
    QCOMPARE(result.at(0).toObject().value("hostname").toString(),
             QStringLiteral("192.168.1.20"));
}

void SettingsManagerMigrationTest::testLegacyRemotePasswordAndExplicitSwitch()
{
    for (int variant = 0; variant < 3; ++variant) {
        const auto path = m_iniPath + QString::number(variant);
        SettingsManager settings(path);
        QVERIFY(settings.load());
        // 旧进程内服务接受最多 256 个 UTF-8 字节，超过旧 Windows 服务的账号栏宽度仍可迁移。
        const auto user = variant == 0 ? QString(256, u'x') : QStringLiteral("测试用户");
        const auto password = ValidCode;
        settings.setString("Server/username", user);
        settings.setString("Server/password", PasswordCrypto::encrypt(user, password));
        settings.setString("Server/tlsCert", "existing");
        settings.setInt("Server/listenPort", 5922);
        if (variant != 0) settings.setBool("Server/passwordEnabled", variant == 1);
        QVERIFY(settings.save());
        QVERIFY(settings.load());
        QVERIFY(settings.initializeAccessCode());
        QCOMPARE(settings.accessCodePending(), variant == 2);
        const auto code = RemoteAccessSettings::load(settings);
        QVERIFY(code && RemoteAccessSettings::validCode(*code));
        if (variant == 2) QVERIFY(*code != password);
        else QVERIFY(*code == password);
        QVERIFY(settings.load());
        QVERIFY(!settings.value("Server/username").isValid());
        QVERIFY(!settings.value("Server/password").isValid());
        QVERIFY(!settings.value("Server/passwordEnabled").isValid());
        QCOMPARE(settings.getString("Server/tlsCert"), QStringLiteral("existing"));
        QCOMPARE(settings.getInt("Server/listenPort"), 5922);
        QVERIFY(RemoteAccessSettings::load(settings) == code);
    }
}

void SettingsManagerMigrationTest::testMalformedLegacySettingsRejected()
{
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    QSignalSpy changes(&settings, &SettingsManager::remoteAccessChanged);
    settings.setBool("Server/passwordEnabled", true);
    QVERIFY(!settings.initializeAccessCode());
    settings.remove("Server/passwordEnabled");
    const auto encrypted = PasswordCrypto::encrypt("admin", ValidCode);
    settings.setString("Server/password", encrypted);
    QVERIFY(!settings.initializeAccessCode());
    for (const auto& user : {QStringLiteral(" admin"), QString(257, 'x'), QStringLiteral("a\0b")}) {
        settings.setString("Server/username", user);
        QVERIFY(!settings.initializeAccessCode());
    }
    settings.setString("Server/username", "admin");
    settings.setString("Server/passwordEnabled", "false");
    QVERIFY(!settings.initializeAccessCode());
    settings.setInt("Server/passwordEnabled", 0);
    QVERIFY(!settings.initializeAccessCode());
    settings.remove("Server/passwordEnabled");
    settings.setBool("Server/password", false);
    QVERIFY(!settings.initializeAccessCode());
    settings.remove("Server/password");
    settings.setBool("Server/username", false);
    QVERIFY(!settings.initializeAccessCode());
    QCOMPARE(changes.count(), 0);
    QVERIFY(!settings.value("Server/accessCode").isValid());
    QVERIFY(!RemoteAccessSettings::load(settings));
}

void SettingsManagerMigrationTest::testObsoleteLegacyPasswordReplaced()
{
    const auto user = QStringLiteral("admin");
    const QStringList passwords{
        QString{}, QStringLiteral("not-encrypted"), PasswordCrypto::encrypt(user, "   "),
        PasswordCrypto::encrypt(user, ValidCode.chopped(1)), PasswordCrypto::encrypt(user, ValidCode + 'x'),
        PasswordCrypto::encrypt(user, ValidCode.toUpper())};
    int index = 0;
    for (const auto& password : passwords) {
        SettingsManager settings(m_iniPath + QString::number(index++));
        QVERIFY(settings.load());
        settings.setString("Server/username", user);
        settings.setBool("Server/passwordEnabled", true);
        if (!password.isEmpty()) settings.setString("Server/password", password);
        QVERIFY(settings.initializeAccessCode());
        QVERIFY(settings.accessCodePending());
        const auto code = settings.accessCode();
        QVERIFY(code && RemoteAccessSettings::validCode(*code));
        QVERIFY(*code != ValidCode); // 不截断、也不将旧码转为小写。
        QVERIFY(settings.load());
        QVERIFY(!settings.value("Server/password").isValid());
        QVERIFY(!settings.value("Server/username").isValid());
        QVERIFY(settings.accessCodePending());
        QVERIFY(settings.accessCode() == code);
    }
}

void SettingsManagerMigrationTest::testAccessCodeGenerationAndRestart()
{
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    QVERIFY(!settings.accessCode());
    QSignalSpy changes(&settings, &SettingsManager::remoteAccessChanged);
    QVERIFY(settings.initializeAccessCode());
    QCOMPARE(changes.count(), 1);
    QVERIFY(settings.accessCodePending());
    const auto first = settings.accessCode();
    QVERIFY(first.has_value());
    const QRegularExpression format(QStringLiteral(
        "\\A(?=.*[a-z])(?=.*[2-9])[a-km-z2-9]{12}\\z"));
    QVERIFY(format.match(*first).hasMatch());
    for (int i = 0; i < 64; ++i) {
        const auto code = RemoteAccessSettings::generate();
        QVERIFY(format.match(code).hasMatch());
        QVERIFY(RemoteAccessSettings::validCode(code));
        QVERIFY(*first != code);
    }
    QFile disk(m_iniPath);
    QVERIFY(disk.open(QIODevice::ReadOnly));
    QVERIFY(!disk.readAll().contains(first->toUtf8()));
    disk.close();
    SettingsManager after(m_iniPath);
    QVERIFY(after.load());
    QSignalSpy resumed(&after, &SettingsManager::remoteAccessChanged);
    QVERIFY(after.initializeAccessCode());
    QCOMPARE(resumed.count(), 0);
    QVERIFY(after.accessCodePending());
    QVERIFY(after.accessCode() == first);
    const auto stale = *first == ValidCode ? OtherCode : ValidCode;
    QVERIFY(!after.confirmAccessCode(stale));
    QVERIFY(after.accessCodePending());
    QVERIFY(after.confirmAccessCode(*first));
    const auto confirmed = after.getString("Server/accessCode");
    QVERIFY(after.confirmAccessCode(*first));
    QVERIFY(after.getString("Server/accessCode") == confirmed);
    QVERIFY(after.load());
    QVERIFY(!after.accessCodePending());
    QVERIFY(after.accessCode() == first);
    QVERIFY(after.initializeAccessCode());
    QVERIFY(after.getString("Server/accessCode") == confirmed);
    QVERIFY(after.accessCode() == first);
    QCOMPARE(resumed.count(), 0);
}

void SettingsManagerMigrationTest::testAccessCodeLimits()
{
    using RemoteAccessSettings::validCode;
    QVERIFY(validCode(QStringLiteral("2aaaaaaaaaaa")));
    QVERIFY(validCode(QStringLiteral("99999999999z")));
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    // 恢复记录只接受服务确认的完整原码，包括空值在内的无效输入都不能生效。
    const auto cipher = PasswordCrypto::seal(LocalAccessCode::Purpose, 'R' + ValidCode);
    QVERIFY(!cipher.isEmpty());
    settings.setString("Server/accessCode", cipher);
    settings.setBool("Server/accessCodeInitialized", true);
    QVERIFY(settings.save());
    QVERIFY(settings.load());
    QVERIFY(settings.accessCodePending());
    QSignalSpy changes(&settings, &SettingsManager::remoteAccessChanged);
    QStringList invalid{QString{}, ValidCode.chopped(1), ValidCode + 'x', ValidCode.toUpper(),
                        QString(12, '2'), QString(12, 'a'), QString(12, ' '), QString(257, 'a')};
    const auto prefix = ValidCode.chopped(1);
    for (const auto ch : QStringLiteral("abcdefghijkmnopqrstuvwxyz23456789"))
        QVERIFY(validCode(prefix + ch));
    for (const auto ch : QStringLiteral("01lA- \t\n中\0")) invalid.append(prefix + ch);
    invalid.append(prefix + QChar(0xd800));
    for (const auto& code : invalid) {
        QVERIFY(!validCode(code));
        QVERIFY(!settings.confirmAccessCode(code));
    }
    QCOMPARE(changes.count(), 0);
    QVERIFY(settings.load());
    QVERIFY(settings.accessCode() == ValidCode);
    QVERIFY(settings.getString("Server/accessCode") == cipher);
    QVERIFY(settings.accessCodePending());
    QVERIFY(settings.confirmAccessCode(ValidCode));
    QVERIFY(!settings.accessCodePending());
    QCOMPARE(changes.count(), 0);
}

void SettingsManagerMigrationTest::testUnusableLocalRecordReplaced()
{
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    settings.setBool("Server/accessCodeInitialized", true);
    const auto cipher = PasswordCrypto::seal(LocalAccessCode::Purpose, 'A' + ValidCode);
    QVERIFY(!cipher.isEmpty());
    auto altered = cipher;
    const int middle = altered.size() / 2;
    altered[middle] = altered.at(middle) == 'C' ? 'D' : 'C';
    QStringList records{QString{}, QStringLiteral("not encrypted"), altered, cipher + '!'};
    for (const auto& record : {'A' + ValidCode.toUpper(), 'P' + ValidCode.chopped(1),
                               'A' + ValidCode + 'x', 'X' + ValidCode}) {
        const auto encrypted = PasswordCrypto::seal(LocalAccessCode::Purpose, record);
        QVERIFY(!encrypted.isEmpty());
        records.append(encrypted);
    }
    // 最后一次只留下已初始化标记，模拟记录丢失。
    for (qsizetype i = 0; i <= records.size(); ++i) {
        if (i == records.size()) settings.remove("Server/accessCode");
        else settings.setString("Server/accessCode", records.at(i));
        QVERIFY(settings.save());
        QVERIFY(settings.load());
        QVERIFY(!settings.confirmAccessCode());
        QVERIFY(!settings.accessCode());
        QSignalSpy changes(&settings, &SettingsManager::remoteAccessChanged);
        QVERIFY(settings.initializeAccessCode());
        QCOMPARE(changes.count(), 1);
        const auto code = settings.accessCode();
        QVERIFY(code && RemoteAccessSettings::validCode(*code));
        QVERIFY(*code != ValidCode);
        const auto pendingCipher = settings.getString("Server/accessCode");
        QVERIFY(settings.load());
        QVERIFY(settings.initializeAccessCode());
        QVERIFY(settings.getString("Server/accessCode") == pendingCipher);
        QVERIFY(settings.accessCodePending());
        QVERIFY(settings.accessCode() == code);
        QCOMPARE(changes.count(), 1);
        const auto pending = LocalAccessCode::query(m_iniPath, {});
        QVERIFY(pending.state == LocalAccessCode::State::Available);
        QVERIFY(pending.record == 'P' + *code);
        const auto old = PasswordCrypto::unseal(LocalAccessCode::Purpose, records.value(i));
        if (old.startsWith('A') || old.startsWith('P')) {
            QVERIFY(!pending.recovery);
            QVERIFY(pending.migrationProof == LocalAccessCode::migrationProof(old.mid(1), *code));
        } else {
            QVERIFY(pending.recovery);
            QVERIFY(pending.migrationProof.isEmpty());
        }
        QVERIFY(!settings.confirmAccessCode());
        QVERIFY(!settings.confirmAccessCode(ValidCode));
        QVERIFY(settings.accessCodePending());
        QVERIFY(settings.confirmAccessCode(*code));
        QVERIFY(!settings.accessCodePending());
        QVERIFY(settings.accessCode() == code);
        QCOMPARE(changes.count(), 1);
        const auto confirmed = LocalAccessCode::query(m_iniPath, {});
        QVERIFY(confirmed.record == 'A' + *code);
        QVERIFY(confirmed.migrationProof.isEmpty() && !confirmed.recovery);
    }
}

#ifdef Q_OS_WIN
void SettingsManagerMigrationTest::testConfirmationWhileRecordIsBusy()
{
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    settings.setString("Server/accessCode", "damaged");
    QVERIFY(settings.initializeAccessCode());
    const auto pending = settings.accessCode();
    QVERIFY(pending && settings.accessCodePending());
    const auto original = settings.getString("Server/accessCode");
    QSignalSpy changes(&settings, &SettingsManager::remoteAccessChanged);
    // 允许读写，暂时禁止替换目标。即使提交始终失败，也不能丢失待确认的新码。
    const auto path = QDir::toNativeSeparators(m_iniPath).toStdWString();
    const auto handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    QVERIFY(handle != INVALID_HANDLE_VALUE);
    const auto confirmed = settings.confirmAccessCode(*pending);
    CloseHandle(handle);
    QVERIFY(!confirmed);
    QVERIFY(settings.load());
    QVERIFY(settings.initializeAccessCode());
    QVERIFY(settings.accessCodePending());
    QCOMPARE(settings.getString("Server/accessCode"), original);
    QVERIFY(settings.accessCode() == pending);
    QVERIFY(settings.confirmAccessCode(*pending));
    QVERIFY(!settings.accessCodePending());
    QCOMPARE(changes.count(), 0);
}
#endif

void SettingsManagerMigrationTest::testRememberedAccessCodesAreBoundToEndpoint()
{
    HistoryEntry entry;
    entry.params.host = "machine.example";
    entry.params.port = 5921;
    entry.params.accessCode = ValidCode;
    ConnectionHistory history;
    history.addOrUpdate(entry);
    QVERIFY(history.entries().first().params.accessCode.isEmpty());
    QVERIFY(!history.save().at(0).toObject().contains("accessCode"));
    entry.params.rememberAccessCode = true;
    history.addOrUpdate(entry);
    const auto first = history.save();
    QVERIFY(!QJsonDocument(first).toJson().contains(entry.params.accessCode.toUtf8()));
    QVERIFY(!first.at(0).toObject().value("accessCode").toString().isEmpty());
    auto bad = first.at(0).toObject();
    bad["port"] = 5922;
    auto other = first.at(0).toObject();
    other["host"] = "other.example";
    auto disabled = first.at(0).toObject();
    disabled["rememberAccessCode"] = false;
    history.load({first.at(0), bad, other, disabled});
    QCOMPARE(history.entries().size(), 4);
    const auto entries = history.entries();
    QCOMPARE(entries[0].params.accessCode, entry.params.accessCode);
    for (int i = 1; i < 4; ++i) {
        QVERIFY(entries[i].params.accessCode.isEmpty());
        QVERIFY(!entries[i].params.rememberAccessCode);
    }
}

void SettingsManagerMigrationTest::testInvalidHistoryCodesAreForgotten()
{
    const auto purpose = QByteArrayLiteral("UltraDesktop/history/v1/remote.example/6201");
    const QJsonObject endpoint{{"host", "remote.example"}, {"port", 6201},
                               {"hostname", "Desk"}, {"viewOnly", true}, {"shareClipboard", false}};
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    for (const auto& invalid : {ValidCode.chopped(1), ValidCode + 'x', ValidCode.toUpper()}) {
        HistoryEntry entry;
        entry.params.host = "remote.example";
        entry.params.accessCode = invalid;
        entry.params.rememberAccessCode = true;
        ConnectionHistory added;
        added.addOrUpdate(entry);
        QCOMPARE(added.entries().size(), 1);
        QVERIFY(added.entries().first().params.accessCode.isEmpty());
        QVERIFY(!added.entries().first().params.rememberAccessCode);

        const auto sealed = PasswordCrypto::seal(purpose, invalid);
        QVERIFY(!sealed.isEmpty());
        QVERIFY(PasswordCrypto::unseal(purpose, sealed) == invalid);
        auto current = endpoint;
        current["rememberAccessCode"] = true;
        current["accessCode"] = sealed;
        auto plain = endpoint;
        plain["password"] = invalid;
        auto encrypted = endpoint;
        encrypted["username"] = "old";
        encrypted["password"] = "ENC:" + PasswordCrypto::encrypt("old", invalid);

        // 每种格式独立加载，避免旧字段的迁移流程掩盖新格式未清理的问题。
        for (const auto& record : {current, plain, encrypted}) {
            ConnectionHistory history;
            QVERIFY(history.load({record}));
            QCOMPARE(history.entries().size(), 1);
            const auto params = history.entries().first().params;
            QVERIFY(params.accessCode.isEmpty());
            QVERIFY(!params.rememberAccessCode);
            const auto saved = history.saveChecked();
            QVERIFY(saved && saved->size() == 1);
            QVERIFY(!saved->first().toObject().contains("accessCode"));
            QVERIFY(!history.load(*saved));

            settings.setConnectionHistory({record});
            QVERIFY(settings.save());
            QVERIFY(settings.load());
            const auto records = settings.connectionHistory();
            QCOMPARE(records.size(), 1);
            const auto cleaned = records.first().toObject();
            QVERIFY(!cleaned.contains("accessCode") && !cleaned.contains("password"));
            QVERIFY(!cleaned.value("rememberAccessCode").toBool());
            for (auto it = endpoint.constBegin(); it != endpoint.constEnd(); ++it)
                QCOMPARE(cleaned.value(it.key()), it.value());
        }
    }
}

void SettingsManagerMigrationTest::testUnreadableAccessCodeSurvivesUnrelatedUpdates()
{
    HistoryEntry entry;
    entry.params.host = "first.example";
    entry.params.accessCode = ValidCode;
    entry.params.rememberAccessCode = true;
    ConnectionHistory history;
    history.addOrUpdate(entry);
    auto inaccessible = history.save().at(0).toObject();
    const auto ciphertext = inaccessible.value("accessCode").toString();
    QVERIFY(!ciphertext.isEmpty());
    // 变更目标端口可模拟解密失败，无需修改系统密钥或真实用户凭据。
    inaccessible["port"] = 5922;
    const QJsonObject legacy{{"host", "second.example"}, {"port", 5921},
                             {"username", "old"}, {"password", OtherCode}};
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    settings.setConnectionHistory({inaccessible, legacy});
    QVERIFY(settings.save());
    QVERIFY(settings.load());
    const auto migrated = settings.connectionHistory();
    QCOMPARE(migrated.at(0).toObject().value("accessCode").toString(), ciphertext);
    history.load(migrated);
    auto original = history.entries().first();
    QVERIFY(original.params.accessCode.isEmpty());
    QVERIFY(!original.params.rememberAccessCode);
    auto other = history.entries().last();
    QCOMPARE(other.params.accessCode, OtherCode);
    other.params.accessCode = ValidCode;
    history.addOrUpdate(other);
    const auto saved = history.saveChecked();
    QVERIFY(saved);
    const auto preserved = saved->at(1).toObject();
    QVERIFY(preserved.value("rememberAccessCode").toBool());
    QCOMPARE(preserved.value("accessCode").toString(), ciphertext);
    history.load(*saved);
    QCOMPARE(history.entries().first().params.accessCode, other.params.accessCode);
    QVERIFY(history.entries().last().params.accessCode.isEmpty());
    QVERIFY(!history.entries().last().params.rememberAccessCode);

    // 此目标成功认证后，记住新码、不再记住、删除均能清理原密文。
    history.addOrUpdate(original);
    QVERIFY(!history.save().at(0).toObject().contains("accessCode"));
    history.load(*saved);
    original.params.accessCode = OtherCode;
    original.params.rememberAccessCode = true;
    history.addOrUpdate(original);
    const auto replaced = history.save();
    history.load(replaced);
    QCOMPARE(history.entries().first().params.accessCode, original.params.accessCode);
    history.load(*saved);
    QVERIFY(history.remove(original.params.host, original.params.port));
    const auto removed = history.save();
    QCOMPARE(removed.size(), 1);
    QCOMPARE(removed.at(0).toObject().value("host").toString(), other.params.host);

    // 另一条旧记录触发迁移时，仍应保留无法解密的 ENC: 密文和解密所需的用户名。
    const QJsonObject unreadable{{"host", "third.example"}, {"username", "old-user"},
                                 {"password", "ENC:not-valid!"}};
    settings.setConnectionHistory({unreadable, legacy});
    QVERIFY(settings.save());
    QVERIFY(settings.load());
    QVERIFY(!history.load(settings.connectionHistory()));
    const auto hidden = history.entries().first();
    QVERIFY(!hidden.params.rememberAccessCode && hidden.params.accessCode.isEmpty());
    const auto retained = history.save().first().toObject();
    QVERIFY(!retained.contains("rememberAccessCode") && !retained.contains("accessCode"));
    QCOMPARE(retained.value("username"), unreadable.value("username"));
    QCOMPARE(retained.value("password"), unreadable.value("password"));
    history.addOrUpdate(hidden);
    QVERIFY(!history.save().first().toObject().contains("password"));
}

void SettingsManagerMigrationTest::testJsonHistoryMigration()
{
    const auto password = ValidCode;
    const QJsonObject first{{"host", "example"}, {"port", 5921}, {"username", "old"},
        {"password", password}, {"shareClipboard", false}};
    const QJsonObject second{{"host", "host2"}, {"port", 5922}, {"username", "other"},
        {"password", "ENC:" + PasswordCrypto::encrypt("other", password)}};
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    settings.setConnectionHistory({first, second});
    settings.setString("trusted_certs/example", "cert");
    QVERIFY(settings.save());
    QVERIFY(settings.load());
    const auto records = settings.connectionHistory();
    QCOMPARE(records.size(), 2);
    ConnectionHistory history;
    history.load(records);
    for (const auto& entry : history.entries()) {
        QVERIFY(entry.params.rememberAccessCode);
        QCOMPARE(entry.params.accessCode, password);
    }
    QVERIFY(!history.entries()[0].params.shareClipboard);
    QCOMPARE(settings.getString("trusted_certs/example"), QStringLiteral("cert"));
    QFile disk(m_iniPath);
    QVERIFY(disk.open(QIODevice::ReadOnly));
    const auto bytes = disk.readAll();
    QVERIFY(!bytes.contains(password.toUtf8()));
    QVERIFY(!bytes.contains("username"));
    QVERIFY(!bytes.contains("password"));
}

void SettingsManagerMigrationTest::testDamagedSettingsAreNotOverwritten()
{
    using namespace RemoteAccessSettings;
    QFile file(m_iniPath);
    SettingsManager settings(m_iniPath);
    for (const auto& data : {QByteArray("{"), QByteArray("[]"), QByteArray(R"({"Server":null})")}) {
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(file.write(data), data.size());
        file.close();
        QVERIFY(!settings.load());
        QVERIFY(settings.loadFailed());
        QVERIFY(!settings.initializeAccessCode());
        QVERIFY(!settings.confirmAccessCode(ValidCode));
        QVERIFY(!load(settings));
        settings.setString("UI/theme", QStringLiteral("dark"));
        QVERIFY(!settings.save());
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), data);
        file.close();
    }
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(file.write("{}"), 2);
    file.close();
    QVERIFY(settings.load());
    QVERIFY(!settings.loadFailed());
    QVERIFY(settings.initializeAccessCode());
    QVERIFY(load(settings).has_value());
    QVERIFY(settings.save());
}

void SettingsManagerMigrationTest::testLegacySettingsReadFailure()
{
    const QByteArray malformed("[Server\nusername=alice\npassword=unreadable\n");
    QFile file(m_iniPath);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(malformed), malformed.size());
    file.close();
    {
        QSettings old(m_iniPath, QSettings::IniFormat);
        QVERIFY(!SettingsManager::readLegacySettings(old));
        QCOMPARE(old.status(), QSettings::FormatError);
    }
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), malformed);
}

void SettingsManagerMigrationTest::testLegacyCredentialConversionFailure()
{
    QSettings old(m_iniPath, QSettings::IniFormat);
    const auto blank = SettingsManager::readLegacySettings(old);
    QVERIFY(blank && blank->isEmpty());
    old.setValue("General/language", "zh_CN");
    const auto empty = SettingsManager::readLegacySettings(old);
    QVERIFY(empty && !empty->isEmpty());
    QCOMPARE(empty->value("Server").toObject().value("password").toString(), QString{});

    const QVariantMap invalid{{QStringLiteral("unexpected"), 1}};
    for (const auto& key : {QStringLiteral("Server/username"), QStringLiteral("Server/password")}) {
        old.setValue(key, invalid);
        old.sync();
        QCOMPARE(old.status(), QSettings::NoError);
        QVERIFY(!SettingsManager::readLegacySettings(old));
        QCOMPARE(old.value(key).toMap(), invalid);
        old.remove(key);
    }
    const auto cipher = PasswordCrypto::encrypt("alice", ValidCode);
    old.setValue("Server/username", "alice");
    old.setValue("Server/password", cipher);
    const auto restored = SettingsManager::readLegacySettings(old);
    QVERIFY(restored.has_value());
    const auto server = restored->value("Server").toObject();
    QCOMPARE(server.value("username").toString(), QStringLiteral("alice"));
    QCOMPARE(server.value("password").toString(), cipher);
    old.setValue("Server/passwordEnabled", false);
    const auto disabled = SettingsManager::readLegacySettings(old);
    QVERIFY(disabled);
    QCOMPARE(disabled->value("Server").toObject().value("passwordEnabled"), QJsonValue(false));
    old.setValue("Server/passwordEnabled", "invalid");
    QVERIFY(!SettingsManager::readLegacySettings(old));
    old.setValue("Server/passwordEnabled", true);
    old.setValue("Server/password", cipher + "!");
    QVERIFY(SettingsManager::readLegacySettings(old).has_value());
    QCOMPARE(old.value("Server/password").toString(), cipher + "!");
}

void SettingsManagerMigrationTest::testRemoteAccessChangedOnlyAfterCommit()
{
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    QSignalSpy changes(&settings, &SettingsManager::remoteAccessChanged);
    QString observed;
    connect(&settings, &SettingsManager::remoteAccessChanged, this, [&] {
        const auto active = RemoteAccessSettings::load(settings);
        QVERIFY(active.has_value());
        const auto persisted = LocalAccessCode::query(m_iniPath, {});
        QVERIFY(persisted.state == LocalAccessCode::State::Available);
        QVERIFY(persisted.record.mid(1) == *active);
        observed = *active;
    }, Qt::DirectConnection);
    QVERIFY(!settings.confirmAccessCode(ValidCode));
    QCOMPARE(changes.count(), 0);
    QVERIFY(settings.initializeAccessCode());
    QCOMPARE(changes.count(), 1);
    QVERIFY(RemoteAccessSettings::validCode(observed));
    const auto first = observed;
    QVERIFY(settings.confirmAccessCode(first));
    QVERIFY(settings.initializeAccessCode());
    QCOMPARE(changes.count(), 1);
    settings.setString("Server/accessCode", "damaged");
    QVERIFY(settings.save());
    QVERIFY(settings.load());
    QVERIFY(!settings.accessCode());
    QCOMPARE(changes.count(), 1);
    QVERIFY(settings.initializeAccessCode());
    QCOMPARE(changes.count(), 2);
    QVERIFY(RemoteAccessSettings::validCode(observed) && observed != first);

    // 目标为临时目录中的子目录，原子写入失败时不能发布新的识别码。
    const auto blockedPath = m_dir.filePath("blocked.json");
    QVERIFY(QDir().mkdir(blockedPath));
    SettingsManager blocked(blockedPath);
    blocked.setInt("Server/listenPort", 5921);
    QSignalSpy failed(&blocked, &SettingsManager::remoteAccessChanged);
    QVERIFY(!blocked.initializeAccessCode());
    QCOMPARE(failed.count(), 0);
    QVERIFY(!blocked.accessCode());
    QVERIFY(!blocked.value("Server/accessCodeInitialized").isValid());
}

void SettingsManagerMigrationTest::testInitializationIsIdempotent()
{
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    SettingsManager second(m_iniPath);
    QVERIFY(second.load());
    QSignalSpy changes(&settings, &SettingsManager::remoteAccessChanged);
    QSignalSpy secondChanges(&second, &SettingsManager::remoteAccessChanged);
    QVERIFY(settings.initializeAccessCode());
    QCOMPARE(changes.count(), 1);
    const auto first = settings.accessCode();
    QVERIFY(first && RemoteAccessSettings::validCode(*first));
    QVERIFY(second.initializeAccessCode());
    QCOMPARE(secondChanges.count(), 0);
    QVERIFY(second.accessCode() == first);
    QVERIFY(second.getString("Server/accessCode") == settings.getString("Server/accessCode"));
    QVERIFY(settings.confirmAccessCode(*first));
    const auto cipher = settings.getString("Server/accessCode");
    const auto legacy = *first == ValidCode ? OtherCode : ValidCode;
    settings.setString("Server/username", "alice");
    settings.setString("Server/password", PasswordCrypto::encrypt("alice", legacy));
    QVERIFY(settings.initializeAccessCode());
    QCOMPARE(changes.count(), 1);
    QVERIFY(settings.load());
    QCOMPARE(settings.getString("Server/accessCode"), cipher);
    QVERIFY(settings.accessCode() == first);
    QVERIFY(!settings.accessCodePending());
    QVERIFY(!settings.value("Server/username").isValid());
    QVERIFY(!settings.value("Server/password").isValid());
}

QTEST_GUILESS_MAIN(SettingsManagerMigrationTest)
#include "test_settingsmanager_migration.moc"
