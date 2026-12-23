#include <QtCore/QByteArray>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QScopeGuard>
#include <QtCore/QString>
#include <QtCore/QTemporaryDir>
#include <QtNetwork/QSslCertificate>
#include <QtNetwork/QSslKey>
#include <QtTest/QTest>

#include <windows.h>
#include <sddl.h>

#include "common/config/AppPaths.h"
#include "common/config/LocalAccessCode.h"
#include "common/config/ProfileMigration.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/crypto/PasswordCrypto.h"
#include "common/crypto/SelfSignedCertificate.h"
#include "common/platform/DeviceIdentity.h"

namespace {
using Owner = AppPaths::ProfileOwner;
using ProfileMigration::Issue;
using ProfileMigration::Result;
using ProfileMigration::Step;
using ProfileMigration::migrate;

const auto Config = QByteArrayLiteral(
    R"({"Server":{"port":5921},"ConnectionHistory":[{"host":"example.invalid","port":6021}]})");
const auto Done = QStringLiteral("profile-migration-v2.done");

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

QByteArray newRecord()
{
    return PasswordCrypto::seal(LocalAccessCode::Purpose,
                                QStringLiteral("A") + RemoteAccessSettings::generate()).toLatin1();
}

// Only ownership is simulated. The filesystem, DPAPI and migration code are real.
Owner administrators(const QString&) { return Owner::Administrators; }
Owner currentUser(const QString&) { return Owner::CurrentUser; }

bool empty(const QTemporaryDir& directory)
{
    return QDir(directory.path()).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
}
} // namespace

class DevelopmentMigrationTest : public QObject
{
    Q_OBJECT

private slots:
    void migratesWithWindowsOwnersAndReportsInvalidMarker()
    {
        QTemporaryDir tree;
        QVERIFY(tree.isValid());
        const auto old = tree.filePath("bin/release/windows/Data");
        const auto target = tree.filePath("profile/release/windows");
        QVERIFY(QDir().mkpath(old) && QDir().mkpath(QFileInfo(target).absolutePath()));
        QVERIFY(AppPaths::profileDirectory(target, true));
        const auto record = newRecord();
        QVERIFY(!record.isEmpty());
        QVERIFY(writeFile(old + "/config.json", Config));
        QVERIFY(writeFile(old + "/access-code.bin", record));
        Issue issue;
        // No injected owner lookup. Exercise Windows owner queries while
        // the source handles are held, using only this disposable tree.
        QCOMPARE(migrate(old, target, AppPaths::safeChain, &issue), Result::Success);
        QCOMPARE(readFile(target + "/config.json"), Config);
        QVERIFY(readFile(target + "/access-code.bin") == record);
        const auto marker = QDir(target).filePath(Done);
        QVERIFY(writeFile(marker, "incomplete"));
        QCOMPARE(migrate(old, target, AppPaths::safeChain, &issue), Result::Unsafe);
        QCOMPARE(issue.step, Step::Marker);
        QCOMPARE(issue.path, marker);
        QVERIFY(readFile(old + "/access-code.bin") == record);
        QVERIFY(readFile(target + "/access-code.bin") == record);
    }

    void currentUserNeedsNoExtraProof()
    {
        static_assert(AppPaths::isolatedProfile);
        QVERIFY(AppPaths::dataDirectory().endsWith("/development-migration"));
        QCOMPARE(LocalAccessCode::userFile(), AppPaths::accessCodeFile());
        QTemporaryDir source, target;
        QVERIFY(source.isValid() && target.isValid());
        const auto owner = AppPaths::profileOwner(source.path());
        QVERIFY(owner == Owner::CurrentUser || owner == Owner::Administrators);
        QVERIFY(writeFile(source.filePath("config.json"), Config));

        Issue issue{};
        QCOMPARE(migrate(source.path(), target.path(), nullptr, &issue, currentUser), Result::Success);
        QCOMPARE(issue.step, Step::None);
        QCOMPARE(readFile(target.filePath("config.json")), Config);
        QVERIFY(!QFileInfo::exists(target.filePath("access-code.bin")));
    }

    void migratesVerifiedRecordsOnce()
    {
        QTemporaryDir source, target;
        QVERIFY(source.isValid() && target.isValid());
        const auto code = source.filePath("access-code.bin");
        const auto encrypted = newRecord();
        QVERIFY(!encrypted.isEmpty() && writeFile(code, encrypted));
        const auto pin = QString(64, 'b') + ".pin";
        const auto backup = QStringLiteral("config.before-import-20261222-101500-1234567890.json");
        QVERIFY(writeFile(source.filePath("config.json"), Config));
        QVERIFY(writeFile(source.filePath(backup), Config));
        QVERIFY(writeFile(source.filePath(pin), QByteArray(32, 'p')));
        QVERIFY(QDir(source.path()).mkdir("logs"));
        QVERIFY(writeFile(source.filePath("logs/UltraDesktop.log"), "fixture"));
        QVERIFY(writeFile(source.filePath("other.txt"), "unrelated"));

        Issue issue{};
        QCOMPARE(migrate(source.path(), target.path(), nullptr, &issue, administrators), Result::Success);
        QCOMPARE(issue.step, Step::None);
        QCOMPARE(readFile(target.filePath("config.json")), Config);
        QCOMPARE(readFile(target.filePath(backup)), Config);
        QCOMPARE(readFile(target.filePath(pin)), QByteArray(32, 'p'));
        QCOMPARE(readFile(target.filePath("logs/UltraDesktop.log")), QByteArray("fixture"));
        QVERIFY(!QFileInfo::exists(target.filePath("other.txt")));
        const auto copied = target.filePath("access-code.bin");
        QVERIFY(readFile(code) == encrypted && readFile(copied) == encrypted);
        QCOMPARE(LocalAccessCode::readRecord({}, copied).state, LocalAccessCode::State::Available);
        QVERIFY(QFileInfo::exists(target.filePath(Done)));

        // Subsequent launches cannot reintroduce a forgotten pin or overwrite local changes.
        QVERIFY(QFile::remove(target.filePath(pin)));
        QVERIFY(writeFile(target.filePath("config.json"), "{}"));
        QCOMPARE(migrate(source.path(), target.path(), nullptr, &issue, administrators), Result::Success);
        QVERIFY(!QFileInfo::exists(target.filePath(pin)));
        QCOMPARE(readFile(target.filePath("config.json")), QByteArray("{}"));
        QCOMPARE(readFile(source.filePath("config.json")), Config);
    }

    void identityAloneProvesOwnershipButCannotMaskAnInvalidCode()
    {
        QTemporaryDir source, target;
        QVERIFY(source.isValid() && target.isValid());
        QSslCertificate certificate;
        QSslKey key;
        QVERIFY(generateSelfSignedCertificate(certificate, key));
        const auto identity = source.filePath("identity.bin");
        QVERIFY(Unattended::saveIdentity(certificate, key, identity));
        const auto original = readFile(identity);
        QVERIFY(!original.isEmpty());
        const auto code = source.filePath("access-code.bin");
        QVERIFY(writeFile(code, "invalid"));
        Issue issue{};
        QVERIFY(migrate(source.path(), target.path(), nullptr, &issue, administrators) != Result::Success);
        QCOMPARE(issue.step, Step::Validate);
        QCOMPARE(issue.path, code);
        QVERIFY(empty(target));
        QVERIFY(QFile::remove(code));
        QCOMPARE(migrate(source.path(), target.path(), nullptr, &issue, administrators), Result::Success);
        QCOMPARE(issue.step, Step::None);
        QVERIFY(readFile(identity) == original && readFile(target.filePath("identity.bin")) == original);
        QVERIFY(!QFileInfo::exists(target.filePath("access-code.bin")));
    }

    void proofRequired_data()
    {
        QTest::addColumn<bool>("root");
        QTest::newRow("administrators-own-directory") << true;
        QTest::newRow("administrators-own-file") << false;
    }

    void proofRequired()
    {
        QFETCH(bool, root);
        QTemporaryDir source, target;
        QVERIFY(source.isValid() && target.isValid());
        const auto lookup = root
            ? +[](const QString& path) { return QFileInfo(path).isDir() ? Owner::Administrators : Owner::CurrentUser; }
            : +[](const QString& path) { return path.endsWith("/config.json") ? Owner::Administrators : Owner::CurrentUser; };
        QVERIFY(writeFile(source.filePath("config.json"), Config));
        Issue issue{};
        QVERIFY(migrate(source.path(), target.path(), nullptr, &issue, lookup) != Result::Success);
        QCOMPARE(issue.step, Step::Proof);
        QCOMPARE(issue.path, source.path());
        QVERIFY(empty(target));
        const auto encrypted = newRecord();
        QVERIFY(!encrypted.isEmpty() && writeFile(source.filePath("access-code.bin"), encrypted));
        QCOMPARE(migrate(source.path(), target.path(), nullptr, &issue, lookup), Result::Success);
        QCOMPARE(readFile(target.filePath("config.json")), Config);
    }

    void refusesOtherOwnersEvenWithValidProof()
    {
        QTemporaryDir source, target;
        QVERIFY(source.isValid() && target.isValid());
        const auto encrypted = newRecord();
        QVERIFY(!encrypted.isEmpty() && writeFile(source.filePath("access-code.bin"), encrypted));
        const auto config = source.filePath("config.json");
        QVERIFY(writeFile(config, Config));
        Issue issue{};
        const auto otherRoot = [](const QString&) { return Owner::Other; };
        QVERIFY(migrate(source.path(), target.path(), nullptr, &issue, otherRoot) != Result::Success);
        QCOMPARE(issue.step, Step::Owner);
        QCOMPARE(issue.path, source.path());
        const auto otherFile = [](const QString& path) {
            return path.endsWith("/config.json") ? Owner::Other : Owner::Administrators;
        };
        QVERIFY(migrate(source.path(), target.path(), nullptr, &issue, otherFile) != Result::Success);
        QCOMPARE(issue.step, Step::Owner);
        QCOMPARE(issue.path, config);
        QVERIFY(empty(target));
        QCOMPARE(readFile(config), Config);
    }

    void rejectsLinkedInputAndConflictingTarget()
    {
        QTemporaryDir source, target;
        QVERIFY(source.isValid() && target.isValid());
        const auto code = source.filePath("access-code.bin");
        const auto encrypted = newRecord();
        QVERIFY(!encrypted.isEmpty() && writeFile(code, encrypted));
        const auto config = source.filePath("config.json");
        const auto alias = source.filePath("extra.json");
        QVERIFY(writeFile(config, Config));
        QVERIFY(CreateHardLinkW(QDir::toNativeSeparators(alias).toStdWString().c_str(),
                                QDir::toNativeSeparators(config).toStdWString().c_str(), nullptr));
        Issue issue{};
        QVERIFY(migrate(source.path(), target.path(), nullptr, &issue, administrators) != Result::Success);
        QCOMPARE(issue.step, Step::Unsafe);
        QCOMPARE(issue.path, config);
        QVERIFY(empty(target));
        QVERIFY(QFile::remove(alias));

        const auto existing = target.filePath("config.json");
        QVERIFY(writeFile(existing, "{}"));
        QCOMPARE(migrate(source.path(), target.path(), nullptr, &issue, administrators), Result::Conflict);
        QCOMPARE(issue.step, Step::Conflict);
        QCOMPARE(issue.path, existing);
        QCOMPARE(readFile(existing), QByteArray("{}"));
        QCOMPARE(readFile(config), Config);
        QVERIFY(readFile(code) == encrypted && !QFileInfo::exists(target.filePath("access-code.bin")));
        QVERIFY(!QFileInfo::exists(target.filePath(Done)));
    }

    void reportsRealReadFailureWithoutPublishing()
    {
        QTemporaryDir source, target;
        QVERIFY(source.isValid() && target.isValid());
        const auto config = source.filePath("config.json");
        QVERIFY(writeFile(config, Config));

        // Refuse just FILE_READ_DATA on this disposable input. Ownership,
        // metadata and deletion rights are unaffected.
        PSECURITY_DESCRIPTOR descriptor{};
        QVERIFY(ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(D;;0x1;;;WD)(A;;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr));
        const auto release = qScopeGuard([descriptor] { LocalFree(descriptor); });
        QVERIFY(SetFileSecurityW(QDir::toNativeSeparators(config).toStdWString().c_str(),
                                 DACL_SECURITY_INFORMATION, descriptor));
        QFile denied(config);
        QVERIFY(!denied.open(QIODevice::ReadOnly));
        Issue issue;
        QVERIFY(migrate(source.path(), target.path(), nullptr, &issue, currentUser) != Result::Success);
        QCOMPARE(issue.step, Step::AccessDenied);
        QCOMPARE(issue.path, config);
        QVERIFY(empty(target));
    }

    void emptyDirectoryCanBeSkipped()
    {
        QTemporaryDir source, target;
        QVERIFY(source.isValid() && target.isValid());
        Issue issue{};
        QCOMPARE(migrate(source.path(), target.path(), nullptr, &issue, administrators), Result::Success);
        QCOMPARE(issue.step, Step::None);
        QVERIFY(empty(source));
        QVERIFY(QFileInfo::exists(target.filePath(Done)));
        QVERIFY(!QFileInfo::exists(target.filePath("config.json")));
    }
};

QTEST_GUILESS_MAIN(DevelopmentMigrationTest)
#include "test_development_migration.moc"
