// SettingsManager 旧 QSettings → JSON 迁移单元测试
//
// 通过 INI 格式 QSettings 注入旧格式数据（并行 StringList，全部为字符串），
// 验证 readLegacyConnectionHistory() 的类型转换、条目校验和边界保护。
// 旧格式事实（源自 git 历史 8ebf055~1 的写入代码）：
//   - port/宽高等 int 存为 QString::number() 数字字符串
//   - bool 存为 "1" / "0"
//   - 时间为 Qt::ISODate 字符串
//   - 密码为 "ENC:" 前缀密文（PasswordCrypto，key=username）

#include <QtTest/QtTest>
#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QRegularExpression>
#include <QtCore/QSettings>
#include <QtCore/QStandardPaths>
#include <QtCore/QTemporaryDir>
#include <QtCore/QVariant>
#include <QtTest/QSignalSpy>

#include "common/config/ConnectionHistory.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/config/SettingsManager.h"
#include "common/crypto/PasswordCrypto.h"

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
    void testInvalidRemotePasswordFailsClosed();
    void testAccessCodeGenerationAndRestart();
    void testAccessCodeLimits();
    void testTamperedCodeFailsClosed();
    void testRememberedAccessCodesAreBoundToEndpoint();
    void testUnreadableAccessCodeSurvivesUnrelatedUpdates();
    void testJsonHistoryMigration();
    void testDamagedSettingsAreNotOverwritten();
    void testLegacySettingsReadFailure();
    void testLegacyCredentialConversionFailure();
    void testRemoteAccessChangedOnlyAfterCommit();
    void testInitializationIsIdempotent();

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
    const QString plainPassword = QStringLiteral("s3cret!");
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
        const auto password = QStringLiteral(" A secret 7 ");
        settings.setString("Server/username", user);
        settings.setString("Server/password", PasswordCrypto::encrypt(user, password));
        settings.setString("Server/tlsCert", "existing");
        settings.setInt("Server/listenPort", 5922);
        if (variant != 0) settings.setBool("Server/passwordEnabled", variant == 1);
        QVERIFY(settings.save());
        QVERIFY(settings.load());
        QVERIFY(settings.initializeAccessCode());
        QCOMPARE(settings.accessCodeGenerated(), variant == 2);
        const auto code = RemoteAccessSettings::load(settings);
        QVERIFY(code);
        if (variant == 2) QVERIFY(*code != password);
        else QCOMPARE(*code, password);
        QVERIFY(settings.load());
        QVERIFY(!settings.value("Server/username").isValid());
        QVERIFY(!settings.value("Server/password").isValid());
        QVERIFY(!settings.value("Server/passwordEnabled").isValid());
        QCOMPARE(settings.getString("Server/tlsCert"), QStringLiteral("existing"));
        QCOMPARE(settings.getInt("Server/listenPort"), 5922);
        QVERIFY(RemoteAccessSettings::load(settings) == code);
    }
}

void SettingsManagerMigrationTest::testInvalidRemotePasswordFailsClosed()
{
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    settings.setBool("Server/passwordEnabled", true);
    QVERIFY(!settings.initializeAccessCode());
    settings.remove("Server/passwordEnabled");
    settings.setString("Server/username", QStringLiteral("admin"));
    QVERIFY(!settings.initializeAccessCode());
    settings.remove("Server/username");
    const auto encrypted = PasswordCrypto::encrypt("admin", "secret");
    settings.setString("Server/password", encrypted);
    QVERIFY(!settings.initializeAccessCode());
    settings.setString("Server/username", QStringLiteral("admin"));
    settings.setString("Server/password", encrypted + "!");
    QVERIFY(!settings.initializeAccessCode());
    settings.setString("Server/password", "AAAA");
    QVERIFY(!settings.initializeAccessCode());
    settings.setString("Server/password", encrypted);
    settings.setString("Server/passwordEnabled", "false");
    QVERIFY(!settings.initializeAccessCode());
    settings.setInt("Server/passwordEnabled", 0);
    QVERIFY(!settings.initializeAccessCode());
    settings.remove("Server/passwordEnabled");
    settings.setString("Server/password", PasswordCrypto::encrypt("admin", "   "));
    QVERIFY(!settings.initializeAccessCode());
    settings.remove("Server/password");
    settings.setBool("Server/username", false);
    QVERIFY(!settings.initializeAccessCode());
    QVERIFY(!settings.accessCodeGenerated());
    QVERIFY(!RemoteAccessSettings::load(settings));
}

void SettingsManagerMigrationTest::testAccessCodeGenerationAndRestart()
{
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    QVERIFY(!settings.accessCode());
    QVERIFY(settings.initializeAccessCode());
    QVERIFY(settings.accessCodeGenerated());
    QVERIFY(settings.accessCodePending());
    const auto first = settings.accessCode();
    QVERIFY(first.has_value());
    const QRegularExpression format(QStringLiteral(
        "^(?=.*[A-Z])(?=.*[a-z])(?=.*[2-9])[A-HJ-NP-Za-km-z2-9]{12}$"));
    QVERIFY(format.match(*first).hasMatch());
    for (int i = 0; i < 64; ++i) {
        const auto code = RemoteAccessSettings::generate();
        QVERIFY(format.match(code).hasMatch());
        QVERIFY(*first != code);
    }
    QFile disk(m_iniPath);
    QVERIFY(disk.open(QIODevice::ReadOnly));
    QVERIFY(!disk.readAll().contains(first->toUtf8()));
    disk.close();
    SettingsManager after(m_iniPath);
    QVERIFY(after.load());
    QVERIFY(after.initializeAccessCode());
    QVERIFY(!after.accessCodeGenerated());
    QVERIFY(after.accessCodePending());
    QVERIFY(after.accessCode() == first);
    QVERIFY(after.confirmAccessCode());
    QVERIFY(after.load());
    QVERIFY(!after.accessCodePending());
    QVERIFY(after.accessCode() == first);
    QVERIFY(after.saveAccessCode("Abc123"));
    QVERIFY(after.load());
    QVERIFY(after.accessCode() == QStringLiteral("Abc123"));
    QVERIFY(after.accessCode() != QStringLiteral("abc123"));
}

void SettingsManagerMigrationTest::testAccessCodeLimits()
{
    using RemoteAccessSettings::validCode;
    QVERIFY(validCode(QString(256, u'中')));
    QVERIFY(!validCode(QString(257, u'p')));
    QVERIFY(!validCode(QStringLiteral("a\0b")));
    QVERIFY(!validCode({}));
    QVERIFY(!validCode(QStringLiteral("  \t\n\u3000")));
    QVERIFY(!validCode(QString(1, QChar(0xD800))));
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    QVERIFY(settings.saveAccessCode("Original"));
    QVERIFY(!settings.saveAccessCode({}));
    QVERIFY(!settings.saveAccessCode(QStringLiteral("\t\u3000")));
    QVERIFY(settings.load());
    QVERIFY(settings.accessCode() == QStringLiteral("Original"));
}

void SettingsManagerMigrationTest::testTamperedCodeFailsClosed()
{
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    QVERIFY(settings.initializeAccessCode());
    const auto cipher = settings.getString("Server/accessCode");
    QVERIFY(!cipher.isEmpty());
    auto altered = cipher;
    const int middle = altered.size() / 2;
    altered[middle] = altered.at(middle) == 'C' ? 'D' : 'C';
    for (const auto& broken : {QString(), QString("not encrypted"), altered, cipher + '!'}) {
        settings.setString("Server/accessCode", broken);
        QVERIFY(settings.save());
        QVERIFY(settings.load());
        QVERIFY(!settings.initializeAccessCode());
        QVERIFY(!settings.confirmAccessCode());
        QVERIFY(!settings.accessCode());
        QCOMPARE(settings.getString("Server/accessCode"), broken);
    }
    settings.remove("Server/accessCode");
    QVERIFY(!settings.initializeAccessCode());
    QVERIFY(settings.saveAccessCode("manual-repair"));
    QVERIFY(settings.accessCode() == QStringLiteral("manual-repair"));
}

void SettingsManagerMigrationTest::testRememberedAccessCodesAreBoundToEndpoint()
{
    HistoryEntry entry;
    entry.params.host = "machine.example";
    entry.params.port = 5921;
    entry.params.accessCode = "UniqueCaseSensitive42";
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

void SettingsManagerMigrationTest::testUnreadableAccessCodeSurvivesUnrelatedUpdates()
{
    HistoryEntry entry;
    entry.params.host = "first.example";
    entry.params.accessCode = "SavedCode42";
    entry.params.rememberAccessCode = true;
    ConnectionHistory history;
    history.addOrUpdate(entry);
    auto inaccessible = history.save().at(0).toObject();
    const auto ciphertext = inaccessible.value("accessCode").toString();
    QVERIFY(!ciphertext.isEmpty());
    // 变更目标端口可模拟解密失败，无需修改系统密钥或真实用户凭据。
    inaccessible["port"] = 5922;
    const QJsonObject legacy{{"host", "second.example"}, {"port", 5921},
                             {"username", "old"}, {"password", "BeforeMigration"}};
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
    QCOMPARE(other.params.accessCode, QStringLiteral("BeforeMigration"));
    other.params.accessCode = "UpdatedCode";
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
    original.params.accessCode = "NewCode42";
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
}

void SettingsManagerMigrationTest::testJsonHistoryMigration()
{
    const auto password = QStringLiteral("LegacyCode42");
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
        QVERIFY(!settings.saveAccessCode("do-not-write"));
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
    const auto cipher = PasswordCrypto::encrypt("alice", "secret");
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
    QVERIFY(!SettingsManager::readLegacySettings(old));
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
        observed = *active;
    }, Qt::DirectConnection);
    QVERIFY(!settings.saveAccessCode({}));
    QCOMPARE(changes.count(), 0);
    QVERIFY(settings.saveAccessCode("one"));
    QCOMPARE(changes.count(), 1);
    QCOMPARE(observed, QStringLiteral("one"));
    QVERIFY(settings.saveAccessCode("one"));
    QCOMPARE(changes.count(), 1);
    QVERIFY(settings.saveAccessCode("two"));
    QCOMPARE(changes.count(), 2);
    QCOMPARE(observed, QStringLiteral("two"));
    SettingsManager blocked(m_dir.path());
    QSignalSpy failed(&blocked, &SettingsManager::remoteAccessChanged);
    QVERIFY(!blocked.saveAccessCode("cannot-write"));
    QCOMPARE(failed.count(), 0);
    QVERIFY(!blocked.accessCode());
}

void SettingsManagerMigrationTest::testInitializationIsIdempotent()
{
    SettingsManager settings(m_iniPath);
    QVERIFY(settings.load());
    QVERIFY(settings.saveAccessCode("saved code"));
    const auto cipher = settings.getString("Server/accessCode");
    settings.setString("Server/username", "alice");
    settings.setString("Server/password", PasswordCrypto::encrypt("alice", "old code"));
    QSignalSpy changes(&settings, &SettingsManager::remoteAccessChanged);
    QVERIFY(settings.initializeAccessCode());
    QCOMPARE(changes.count(), 0);
    QCOMPARE(settings.getString("Server/accessCode"), cipher);
    QVERIFY(settings.accessCode() == QStringLiteral("saved code"));
    QVERIFY(!settings.value("Server/username").isValid());
    QVERIFY(!settings.value("Server/password").isValid());
}

QTEST_GUILESS_MAIN(SettingsManagerMigrationTest)
#include "test_settingsmanager_migration.moc"
