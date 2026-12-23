#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>

#include <QtCore/QDir>
#include <QtCore/QLibrary>
#include <QtCore/QScopeGuard>
#include <QtCore/QStandardPaths>
#include <QtCore/QTemporaryDir>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QNetworkProxy>
#include <QtNetwork/QPasswordDigestor>
#include <QtNetwork/QSslConfiguration>
#include <QtNetwork/QSslSocket>
#include <QtTest/QTest>

#include "BuildVersion.h"
#include "app/WindowsServiceInfo.h"
#include "client/network/ConnectionManager.h"
#include "common/config/ProfileMigration.h"
#include "common/config/ProtocolConstants.h"
#include "common/config/SecurityConstants.h"
#include "common/crypto/PasswordCrypto.h"
#include "common/error/RdError.h"
#include "common/network/AccessProof.h"
#include "common/platform/DeviceIdentity.h"
#include "common/platform/LoopbackIdentity.h"
#include "common/platform/ServiceIdentity.h"
#include "server/service/TcpServer.h"
#include "unattended/windows/Console.h"
#include "unattended/windows/ConsoleRecord.h"
#include "unattended/windows/FrameContent.h"
#include "unattended/windows/Peer.h"
#include "unattended/windows/ProviderUpdate.h"
#include "unattended/windows/ServiceHealth.h"
#include "unattended/windows/ServiceStartup.h"
#include "unattended/windows/SignInFrame.h"
#include "unattended/windows/UpdatePolicy.h"

#include <aclapi.h>
#include <credentialprovider.h>
#include <sddl.h>

QString Unattended::identityPath() {
    static QTemporaryDir location;
    if (!location.isValid()) return {};
    const auto profile = QCoreApplication::instance()->property("testProfile").toString();
    const auto path = profile.isEmpty() ? location.path() : location.filePath(profile);
    return QDir().mkpath(path) ? QDir(path).filePath("identity.bin") : QString{};
}

using namespace Unattended;

// 模拟前端的零填充消息。MSVC Debug 的 wcscpy_s 会将 NUL 后的缓冲区填充为 0xfe。
template<size_t N>
void copyField(wchar_t (&field)[N], const wchar_t* text) {
    const auto size = wcslen(text);
    QVERIFY(size < N);
    std::fill_n(field, N, wchar_t{});
    std::copy_n(text, size, field);
}

class UnattendedTest : public QObject {
    Q_OBJECT
    TcpServer serverIdentity;
    TcpServer clientIdentity;
private slots:
    void signInFrameRequiresValidContent() {
        auto frame = std::make_unique<SignInFrame>();
        QVERIFY(!frame->usable());
        frame->width = 640;
        frame->height = 480;
        QVERIFY(!frame->usable());
        std::fill_n(frame->pixels, 640, 0xff000000u);
        QVERIFY(!frame->usable());
        QVERIFY(!hasVisiblePixels(frame->pixels, 640, 480, 640));
        std::fill_n(frame->pixels + 640, 640, 0x004060c0u);
        QVERIFY(frame->usable());
        QVERIFY(hasVisiblePixels(frame->pixels, 640, 480, 640));
        frame->width = SignInFrame::MaxWidth + 1;
        QVERIFY(!frame->usable());
        frame->width = 640;
        frame->height = SignInFrame::MaxHeight + 1;
        QVERIFY(!frame->usable());
        std::uint32_t padded[] = {0u, 0u, 0xffu, 0xff000000u, 0u, 0xffu};
        QVERIFY(!hasVisiblePixels(padded, 2, 2, 3));
        QVERIFY(!hasVisiblePixels(padded, 3, 2, 2));
    }
    void initTestCase() {
        QCoreApplication::setApplicationVersion(QStringLiteral("5.0.0"));
        QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
        QVERIFY(serverIdentity.generateSelfSignedCertificate());
        QVERIFY(clientIdentity.generateSelfSignedCertificate());
    }
    void userIdentityMigrationIsIsolatedAndOneTime() {
        QTemporaryDir oldProfile, profile;
        QVERIFY(oldProfile.isValid() && profile.isValid());
        QVERIFY(saveIdentity(clientIdentity.sslCertificate(), clientIdentity.sslPrivateKey(), oldProfile.filePath("identity.bin")));
        const auto write = [](const QString& path, const QByteArray& value) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(value) == value.size();
        };
        const auto code = PasswordCrypto::seal(LocalAccessCode::Purpose, QStringLiteral("Aabcd2345efgh")).toLatin1();
        QVERIFY(!code.isEmpty() && write(oldProfile.filePath("access-code.bin"), code));
        const auto pin = QString(64, 'a') + ".pin";
        QVERIFY(write(oldProfile.filePath(pin), QByteArray(32, 'x')));
        QVERIFY(write(oldProfile.filePath("config.json"), R"({"ConnectionHistory":[{"host":"example"}]})"));
        QVERIFY(write(oldProfile.filePath("other.pin"), QByteArray(32, 'y')));
        QCOMPARE(ProfileMigration::migrate(oldProfile.path(), profile.path()), ProfileMigration::Result::Success);
        QSslCertificate cert;
        QSslKey key;
        QVERIFY(loadIdentity(cert, key, profile.filePath("identity.bin")));
        QCOMPARE(cert, clientIdentity.sslCertificate());
        QVERIFY(LocalAccessCode::readRecord({}, profile.filePath("access-code.bin")).state == LocalAccessCode::State::Available);
        QVERIFY(QFile::exists(oldProfile.filePath("access-code.bin")));
        QVERIFY(QFile::exists(profile.filePath(pin)));
        QVERIFY(!QFile::exists(profile.filePath("other.pin")));
        QVERIFY(QFile::exists(profile.filePath("config.json")));
        QCOMPARE(key, clientIdentity.sslPrivateKey());
        QVERIFY(QFile::remove(profile.filePath(pin)));
        QCOMPARE(ProfileMigration::migrate(oldProfile.path(), profile.path()), ProfileMigration::Result::Success);
        QVERIFY(!QFile::exists(profile.filePath(pin)));
    }
    void serviceIdentityStoresRemainSeparate() {
        using namespace ServiceIdentity;
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        const auto production = directory(fixture.path(), false);
        const auto development = directory(fixture.path(), true);
        QCOMPARE(production, fixture.filePath("UltraDesktop-Service"));
        QCOMPARE(development, fixture.filePath("UltraDesktop-Development-Service"));
        QVERIFY(directory({}, false).isEmpty());
        QVERIFY(QDir().mkdir(production) && QDir().mkdir(development));
        // Elevated test processes may create Administrators-owned temporary
        // folders. The actual owner determines whether they can be pinned.
        const auto native = QDir::toNativeSeparators(production).toStdWString();
        PSID owner{};
        PSECURITY_DESCRIPTOR descriptor{};
        QCOMPARE(GetNamedSecurityInfoW(native.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
            &owner, nullptr, nullptr, nullptr, &descriptor), DWORD(ERROR_SUCCESS));
        const auto release = qScopeGuard([descriptor] { LocalFree(descriptor); });
        QVERIFY(owner);
        const bool machineOwned = IsWellKnownSid(owner, WinLocalSystemSid)
            || IsWellKnownSid(owner, WinBuiltinAdministratorsSid);
        QCOMPARE(bool(pinItem(production, true)), machineOwned);
        QVERIFY(!pinItem(production, false));
        const auto old = fixture.filePath("old/Data/service/identity.bin");
        const auto target = production + "/identity.bin";
        const auto dev = development + "/identity.bin";
        QSslCertificate certificate;
        QSslKey key;
        // Simulate the ownership check only. Use real DPAPI and temporary
        // files for the read, compare, publish and read-back operations.
        const auto allow = [](const QString&) { return true; };
        const auto deny = [](const QString&) { return false; };
        QCOMPARE(restore(target, {}, true, certificate, key, allow), State::Required);
        QCOMPARE(restore(target, {}, false, certificate, key, allow), State::Missing);
        QCOMPARE(restore(target, {old}, false, certificate, key, allow), State::SourceMissing);
        QVERIFY(!QFile::exists(target));
        QVERIFY(saveIdentity(serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey(), old));
        QCOMPARE(restore(target, {old}, true, certificate, key, deny), State::SourceAccess);
        QVERIFY(!QFile::exists(target));
        const auto sourceOnly = [&](const QString& path) { return path == old; };
        QCOMPARE(restore(target, {old}, true, certificate, key, sourceOnly), State::PublishFailed);
        QVERIFY(QFile::remove(target));
        QCOMPARE(restore(target, {old}, true, certificate, key, allow), State::Ready);
        QCOMPARE(certificate, serverIdentity.sslCertificate());
        QCOMPARE(key, serverIdentity.sslPrivateKey());
        QVERIFY(QFile::exists(old) && !QFile::exists(dev));
        QFile saved(target);
        QVERIFY(saved.open(QIODevice::ReadOnly));
        const auto original = saved.readAll();
        saved.close();
        QCOMPARE(restore(target, {old}, true, certificate, key, deny), State::TargetAccess);
        QCOMPARE(restore(target, {dev}, true, certificate, key, allow), State::SourceMissing);
        QCOMPARE(restore(target, {old}, true, certificate, key, allow), State::Ready);
        QVERIFY(publish(dev, clientIdentity.sslCertificate(), clientIdentity.sslPrivateKey()));
        QVERIFY(!publish(target, clientIdentity.sslCertificate(), clientIdentity.sslPrivateKey()));
        QCOMPARE(restore(target, {dev}, true, certificate, key, allow), State::Conflict);
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(saved.readAll(), original);
        saved.close();
        QFile bad(dev);
        QVERIFY(bad.open(QIODevice::WriteOnly));
        QCOMPARE(bad.write("broken"), 6);
        bad.close();
        QCOMPARE(restore(dev, {old}, false, certificate, key, allow), State::TargetInvalid);
        QCOMPARE(restore(target, {dev}, true, certificate, key, allow), State::SourceInvalid);
        QCOMPARE(bad.size(), 6);
        QCOMPARE(restore(target, {}, true, certificate, key, allow), State::Ready);
        QCOMPARE(certificate, serverIdentity.sslCertificate());
    }
    void serviceStartupReportsStableFailureCodes() {
        using ServiceStartup::Failure;
        const Failure failures[] = {
            Failure::Deployment, Failure::ControlPipe, Failure::Transaction, Failure::FrontendPath,
            Failure::FrontendDigest, Failure::AccessSettings, Failure::StoreDirectory,
            Failure::FormerStoreDirectory, Failure::LegacyProfile, Failure::SourceMissing,
            Failure::SourceAccess, Failure::SourceInvalid, Failure::TargetAccess, Failure::TargetInvalid,
            Failure::Conflict, Failure::IdentityRequired, Failure::GenerateCertificate,
            Failure::PublishIdentity, Failure::Other
        };
        DWORD expected = 4101;
        for (const auto failure : failures) {
            const auto status = ServiceStartup::status(SERVICE_STOPPED, failure);
            QCOMPARE(status.dwWin32ExitCode, DWORD(ERROR_SERVICE_SPECIFIC_ERROR));
            QCOMPARE(status.dwServiceSpecificExitCode, expected);
            ++expected;
        }
        QCOMPARE(expected, DWORD(4120));
        for (const auto state : {SERVICE_START_PENDING, SERVICE_RUNNING, SERVICE_STOP_PENDING, SERVICE_STOPPED}) {
            const auto status = ServiceStartup::status(state);
            QCOMPARE(status.dwWin32ExitCode, DWORD(NO_ERROR));
            QCOMPARE(status.dwServiceSpecificExitCode, DWORD(0));
        }
        using ServiceIdentity::State;
        using ServiceStartup::identityFailure;
        QCOMPARE(identityFailure(State::Ready), Failure::Success);
        QCOMPARE(identityFailure(State::SourceMissing), Failure::SourceMissing);
        QCOMPARE(identityFailure(State::SourceAccess), Failure::SourceAccess);
        QCOMPARE(identityFailure(State::SourceInvalid), Failure::SourceInvalid);
        QCOMPARE(identityFailure(State::TargetAccess), Failure::TargetAccess);
        QCOMPARE(identityFailure(State::TargetInvalid), Failure::TargetInvalid);
        QCOMPARE(identityFailure(State::Conflict), Failure::Conflict);
        QCOMPARE(identityFailure(State::Required), Failure::IdentityRequired);
        QCOMPARE(identityFailure(State::PublishFailed), Failure::PublishIdentity);
    }
    void serviceIdentityRequiresMachineOwnerWithoutAclTemplate() {
        const auto check = [](const wchar_t* sddl) {
            PSECURITY_DESCRIPTOR descriptor{};
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    sddl, SDDL_REVISION_1, &descriptor, nullptr)) return false;
            const auto cleanup = qScopeGuard([descriptor] { LocalFree(descriptor); });
            PSID owner{};
            BOOL defaulted{};
            return GetSecurityDescriptorOwner(descriptor, &owner, &defaulted)
                && ServiceIdentity::isServiceOwner(owner);
        };
        QVERIFY(!ServiceIdentity::isServiceOwner(nullptr));
        QVERIFY(check(L"O:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"));
        QVERIFY(check(L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"));
        QVERIFY(!check(L"O:BUD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"));
        QVERIFY(!check(L"O:S-1-5-21-1-2-3-1001D:(A;;FA;;;SY)"));
        QVERIFY(check(L"O:SY"));
        QVERIFY(check(L"O:SYD:P(A;OICI;FA;;;SY)"));
        QVERIFY(check(L"O:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;S-1-5-21-1-2-3-1001)"));
        QVERIFY(check(L"O:BAD:(A;ID;FA;;;SY)(A;ID;FA;;;BA)(A;ID;GR;;;BU)"));
    }
    void dpapiIdentity() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto file = dir.filePath("test.bin");
        QVERIFY(saveIdentity(clientIdentity.sslCertificate(), clientIdentity.sslPrivateKey(), file));
        QSslCertificate cert;
        QSslKey key;
        QVERIFY(loadIdentity(cert, key, file));
        QCOMPARE(cert, clientIdentity.sslCertificate());
        QVERIFY(key.toDer() == clientIdentity.sslPrivateKey().toDer());
        QFile record(file);
        QVERIFY(record.open(QIODevice::ReadWrite));
        auto bytes = record.readAll();
        QVERIFY(!bytes.contains("PRIVATE KEY"));
        QVERIFY(bytes.size() > 16);
        bytes.back() ^= 1;
        QVERIFY(record.seek(0));
        QCOMPARE(record.write(bytes), bytes.size());
        record.close();
        QVERIFY(!loadIdentity(cert, key, file));
        QVERIFY(key.isNull() && cert.isNull());
    }

    void upgradeDefersPolicyMigration() {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QDir package(temp.path());
        QVERIFY(!UpdatePolicy::awaitingUpdate(package));
        QFile lock(package.filePath(".update.lock"));
        QVERIFY(lock.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        QVERIFY(UpdatePolicy::awaitingUpdate(package));
        lock.close();
        QVERIFY(lock.remove());
        QVERIFY(!UpdatePolicy::awaitingUpdate(package));
    }

    void scheduledProviderQueue() {
        using namespace Unattended::ProviderUpdate;
        const QDir root(QStringLiteral("C:/Program Files/UltraDesktop Unattended"));
        const auto prefix = QStringLiteral("\\??\\");
        const auto source = prefix + QDir::toNativeSeparators(root.filePath(Pending));
        const auto target = prefix + QDir::toNativeSeparators(root.filePath(Provider));
        const auto unrelated = prefix + QStringLiteral("C:\\other.tmp");
        const auto pair = [](const QString& from, const QString& to) {
            return from + QChar{} + to + QChar{};
        };
        const auto scheduled = pair(source, '!' + target);
        // 前面可能混有删除项。不得把空目标理解成整个列表的结尾。
        QVERIFY(hasReplacement(root, pair(unrelated, {}) + scheduled.toLower() + QChar{}));
        QVERIFY(hasReplacement(root, scheduled + pair(unrelated, {}) + QChar{}));
        QVERIFY(hasReplacement(root, {}, scheduled + QChar{}));
        QVERIFY(hasReplacement(root, scheduled, pair(unrelated, {})));
        QVERIFY(!hasReplacement(root, scheduled, scheduled));
        QVERIFY(!hasReplacement(root, scheduled, pair(target, {})));
        QVERIFY(!hasReplacement(root, scheduled, unrelated));
        QVERIFY(!hasReplacement(root, {}));
        QVERIFY(!hasReplacement(root, pair(source, target)));
        QVERIFY(!hasReplacement(root, pair(unrelated, '!' + target)));
        QVERIFY(!hasReplacement(root, pair(source, '!' + unrelated)));
        QVERIFY(!hasReplacement(root, scheduled + scheduled));
        QVERIFY(!hasReplacement(root, scheduled + pair(target, {})));
        QVERIFY(!hasReplacement(root, scheduled + pair(unrelated, '!' + source)));
        QVERIFY(!hasReplacement(root, scheduled + unrelated + QChar{}));
        QVERIFY(!hasReplacement(root, scheduled.chopped(1)));
    }

    void scheduledProviderPackage() {
        using namespace Unattended::ProviderUpdate;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QDir root(temp.path());
        const char* const files[] = {"UltraDesktopService.exe", Provider, "tls/backend.dll"};
        QVERIFY(root.mkdir("tls"));
        const auto write = [&](const QString& name, const QByteArray& bytes) {
            QFile file(root.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush();
        };
        QVERIFY(write(files[0], "service"));
        QVERIFY(write(files[2], "backend"));
        QVERIFY(write(Provider, "new"));
        const auto expected = UpdatePolicy::digest(root, files);
        QCOMPARE(expected.size(), 64);
        const auto contract = QByteArray(64, 'a');
        const auto current = QString::fromLatin1(contract + ':' + UpdatePolicy::frontendDigest(root.filePath(Provider)).toHex());
        bool registered = true;
        int queries = 0;
        const auto check = [&](const QString& record) {
            return ProviderUpdate::inspect(root, files, expected, contract, record,
                                           [&](const QDir&) { ++queries; return registered; });
        };
        QCOMPARE(check({}), State::Normal);
        QCOMPARE(check(current), State::Normal);
        QVERIFY(write(Provider, "old"));
        const auto record = current + ':' + QString::fromLatin1(UpdatePolicy::frontendDigest(root.filePath(Provider)).toHex());
        QCOMPARE(check(record), State::MissingStagedFile);
        QVERIFY(write(Pending, "new"));
        QCOMPARE(check({}), State::InvalidRecord);
        QCOMPARE(check(current), State::InvalidRecord);
        QCOMPARE(check(record + ":invalid"), State::InvalidRecord);
        QCOMPARE(check(QString(64, 'b') + record.sliced(64)), State::DifferentPackage);
        QVERIFY(write(Pending, "bad"));
        QCOMPARE(check(record), State::InvalidRecord);
        QVERIFY(write(Pending, "new"));
        QVERIFY(write(Provider, "bad"));
        QCOMPARE(check(record), State::InvalidRecord);
        QVERIFY(write(Provider, "old"));
        QVERIFY(write(files[2], "different"));
        QCOMPARE(check(record), State::DifferentPackage);
        QVERIFY(write(files[2], "backend"));
        QCOMPARE(queries, 0);
        QCOMPARE(check(record.toUpper()), State::Scheduled);
        registered = false;
        QCOMPARE(check(record), State::InvalidQueue);
        // 仅在测试目录模拟系统重启后已完成替换。历史旧摘要不应再触发队列检查。
        QVERIFY(QFile::remove(root.filePath(Provider)));
        QVERIFY(QFile::rename(root.filePath(Pending), root.filePath(Provider)));
        QCOMPARE(check(record), State::Normal);
        QCOMPARE(UpdatePolicy::digest(root, files), expected);
        QCOMPARE(queries, 2);
    }

    void automaticUpdatePolicy() {
        using namespace Unattended::UpdatePolicy;
        const char* const files[] = {"service.exe", "tls/backend.dll"};
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QDir root(dir.path());
        QVERIFY(root.mkdir("tls"));
        QVERIFY(digest(root, files).isEmpty());
        for (const auto* name : files) {
            QFile file(root.filePath(QString::fromLatin1(name)));
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write("old"), 3);
        }
        const auto previous = digest(root, files);
        QCOMPARE(previous.size(), 64);
        QFile plugin(root.filePath("tls/backend.dll"));
        QVERIFY(plugin.open(QIODevice::WriteOnly));
        QCOMPARE(plugin.write("new"), 3);
        plugin.close();
        const auto next = digest(root, files);
        QVERIFY(next != previous);
        const auto version = QStringLiteral("4.0.0");
        QCOMPARE(decide(next, next, next, version, version), Decision::Unchanged);
        QCOMPARE(decide(next, next, previous, version, version), Decision::Update);
        QCOMPARE(decide(next, next, previous, version, {}), Decision::Update);
        QCOMPARE(decide(next, previous, next, version, {}), Decision::InvalidPackage);
        QCOMPARE(decide(next, next, {}, version, {}), Decision::InvalidInstallation);
        QCOMPARE(decide(next, next, previous, version, "4.1.0"), Decision::NewerInstalled);
        QCOMPARE(decide(next, next, {}, version, {}, Registration::Missing), Decision::Install);
        QCOMPARE(decide(next, previous, {}, version, {}, Registration::Missing), Decision::InvalidPackage);
        QCOMPARE(decide(next, next, next, version, {}, Registration::Stopped), Decision::Start);
        QCOMPARE(decide(next, next, next, version, version, Registration::Running, false), Decision::Start);
        QCOMPARE(decide(next, next, previous, version, {}, Registration::Stopped), Decision::Update);
        QCOMPARE(decide(next, next, next, version, "3.9.0"), Decision::Update);
        QCOMPARE(decide(next, next, next, version, {}, Registration::Invalid), Decision::InvalidInstallation);
        const char* const withPlatform[] = {"service.exe", "tls/backend.dll", "platforms/qwindows.dll"};
        QVERIFY(digest(root, withPlatform).isEmpty());
        QCOMPARE(decide(next, next, digest(root, withPlatform, true), version, {}), Decision::Update);
        const char* const missingService[] = {"UltraDesktopService.exe"};
        QVERIFY(digest(root, missingService, true).isEmpty());
    }

    void frontendDirectoryBinding() {
        using namespace Unattended::UpdatePolicy;
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        QDir root(fixture.path());
        QVERIFY(root.mkpath("Program Files/UltraDesktop"));
        const auto app = root.filePath("Program Files/UltraDesktop");
        const auto image = app + "/UltraDesktop.exe";
        QFile program(image);
        QVERIFY(program.open(QIODevice::WriteOnly));
        QCOMPARE(program.write("test frontend"), 13);
        program.close();

        const auto official = serviceDirectory(false) + "/UltraDesktopService.exe";
        Deployment profile{"Installed", image, official};
        QVERIFY(!profile.valid());
        QVERIFY(!profile.matchesFrontend(image));
        FILE_ID_INFO id{};
        {
            Handle folder(CreateFileW(QDir::toNativeSeparators(app).toStdWString().c_str(),
                                      FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
            QVERIFY(folder);
            QVERIFY(GetFileInformationByHandleEx(folder.value, FileIdInfo, &id, sizeof(id)));
        }
        const QByteArray raw(reinterpret_cast<const char*>(&id), sizeof(id));
        QCOMPARE(parseDirectoryId(raw.toHex()), raw);
        QCOMPARE(parseDirectoryId(raw.toHex().toUpper()), raw);
        QVERIFY(parseDirectoryId(QByteArray(48, '0')).isEmpty());
        QVERIFY(parseDirectoryId(raw.toHex().left(47)).isEmpty());
        QVERIFY(parseDirectoryId(raw.toHex().left(47) + 'g').isEmpty());
        profile.frontendDirectoryId = raw;
        QVERIFY(profile.valid());
        QVERIFY(profile.matchesFrontend(QDir::toNativeSeparators(image)));
        QVERIFY(!profile.matchesFrontend(root.filePath("other/UltraDesktop.exe")));
        for (const int offset : {0, 8, 23}) {
            profile.frontendDirectoryId[offset] ^= 1;
            QVERIFY(!profile.matchesFrontend(image));
            profile.frontendDirectoryId = raw;
        }
        {
            FrontendHandles held;
            QVERIFY(profile.matchesFrontend(image, &held));
            QVERIFY(!MoveFileW(QDir::toNativeSeparators(app).toStdWString().c_str(),
                               QDir::toNativeSeparators(app + ".moved").toStdWString().c_str()));
            QCOMPARE(frontendDigest(image).size(), 32);
        }
        QVERIFY(root.rename("Program Files", "Former"));
        QVERIFY(profile.valid()); // SCM checks at startup do not depend on the frontend drive.
        QVERIFY(!profile.matchesFrontend(image));
        QVERIFY(root.mkpath("Program Files/UltraDesktop"));
        const auto previous = root.filePath("Former/UltraDesktop/UltraDesktop.exe");
        QVERIFY(QFile::copy(previous, image));
        QCOMPARE(frontendDigest(previous), frontendDigest(image));
        QVERIFY(!profile.matchesFrontend(image)); // identical contents in a substituted directory
    }

    void installationLockRestrictsIdentityMigration() {
        using namespace Unattended::UpdatePolicy;
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        const QDir dir(fixture.path());
        QCOMPARE(maintenanceKind(dir), Maintenance::Invalid);
        const QByteArray transaction("abcdef0123456789ABCDEF0123456789");
        const auto check = [&](const QByteArray& marker, Maintenance expected) {
            QFile lock(dir.filePath(".update.lock"));
            QVERIFY(lock.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(lock.write(marker), marker.size());
            lock.close();
            QCOMPARE(maintenanceKind(dir), expected);
        };
        check(transaction, Maintenance::Regular);
        check("split:" + transaction, Maintenance::Split);
        check("split:", Maintenance::Invalid);
        check("SPLIT:" + transaction, Maintenance::Invalid);
        check("split:" + transaction.left(31) + 'z', Maintenance::Invalid);
        check("split:" + transaction + '\n', Maintenance::Invalid);
        check(transaction.left(31), Maintenance::Invalid);
    }

    void deploymentBindsFrontendAndIsolatesRecords() {
        using UpdatePolicy::Maintenance;
        const auto programs = AppPaths::knownFolder(FOLDERID_ProgramFiles);
        QVERIFY(!programs.isEmpty());
        const auto official = programs + "/UltraDesktop-Service/UltraDesktopService.exe";
        const auto development = programs + "/UltraDesktop Development/UltraDesktopService.exe";
        UpdatePolicy::Deployment profile{"Installed", "D:/App/UltraDesktop.exe", official};
        profile.frontendDirectoryId = QByteArray(sizeof(FILE_ID_INFO), '1');
        QVERIFY(!profile.matchesFrontend("D:/Copy/UltraDesktop.exe"));
        const auto command = '"' + QDir::toNativeSeparators(official) + '"';
        QVERIFY(profile.matchesServiceCommand(command));
        QVERIFY(!profile.matchesServiceCommand(official));
        QVERIFY(!profile.matchesServiceCommand(command + " --check-update"));
        QVERIFY(profile.legacyStore(Maintenance::Invalid).isEmpty());
        QVERIFY(profile.legacyStore(Maintenance::Regular).isEmpty());
        QCOMPARE(profile.legacyStore(Maintenance::Split), QStringLiteral("D:/App/Data/service"));
        const auto user = QStringLiteral("C:/Users/user/AppData/Local/UltraDesktop");
        QCOMPARE(profile.userData(user), user);
        QVERIFY(profile.userData({}).isEmpty());
        for (const auto& invalid : {development, QStringLiteral("D:/App/UltraDesktopService.exe"),
                                    QStringLiteral("D:/Other/UltraDesktopService.exe"),
                                    programs + "/UltraDesktop-Service/../UltraDesktopService.exe"}) {
            profile.service = invalid;
            QVERIFY(!profile.valid());
            QVERIFY(!profile.matchesFrontend(profile.frontend));
            QVERIFY(profile.legacyStore(Maintenance::Split).isEmpty());
        }
        profile.service = official;
        for (const auto& invalid : {programs + "/UltraDesktop-Service/UltraDesktop.exe",
                                    programs + "/ultradesktop-service/plugins/UltraDesktop.exe",
                                    programs + "/UltraDesktop.exe", QStringLiteral("D:/UltraDesktop.exe"),
                                    QStringLiteral("D:/App/other/../UltraDesktop.exe"),
                                    QStringLiteral("D:/App./UltraDesktop.exe"),
                                    QStringLiteral("//server/share/UltraDesktop.exe")}) {
            profile.frontend = invalid;
            QVERIFY(!profile.valid());
        }
        profile.frontend = programs + "/UltraDesktop/UltraDesktop.exe";
        QVERIFY(profile.valid());
        profile.kind = "Development";
        QVERIFY(!profile.valid());
        profile.service = development;
        profile.frontend = "D:/custom/bin/debug/windows/UltraDesktop.exe";
        profile.frontendDirectoryId.clear();
        QVERIFY(profile.valid());
        QVERIFY(profile.matchesFrontend("d:/CUSTOM/bin/debug/windows/UltraDesktop.exe"));
        QCOMPARE(profile.legacyStore(Maintenance::Regular), programs + "/UltraDesktop Development/Data/service");
        QVERIFY(!profile.matchesServiceCommand(command));
        QVERIFY(profile.userData(user).isEmpty());
        profile.developmentData = "E:/Project/data/debug/windows";
        QCOMPARE(profile.userData(user), profile.developmentData);
        profile.developmentData = "E:/Project/data/release/windows";
        QVERIFY(profile.userData(user).isEmpty());
        profile.developmentData = "E:/Project/../data/debug/windows";
        QVERIFY(profile.userData(user).isEmpty());
        profile.migrateLegacy = true;
        QVERIFY(!profile.valid());
        profile.kind = "Portable";
        QVERIFY(!profile.valid());
    }

    void statusFileVersions() {
        using WindowsServiceInfo::FileState;
        QString version;
        QCOMPARE(WindowsServiceInfo::readVersion(QString::fromUtf8(UD_SERVICE_PATH), version), FileState::Available);
        QCOMPARE(version, QStringLiteral(UD_FULL_VERSION_STR));
        QCOMPARE(version.section('.', 0, 2), QStringLiteral(UD_SERVICE_VERSION));
        QVERIFY(!AppVersion::parse(version));
        QCOMPARE(WindowsServiceInfo::readVersion(QString::fromUtf8(UD_PROVIDER_PATH), version), FileState::NoVersion);
        QVERIFY(version.isEmpty());
        QCOMPARE(WindowsServiceInfo::readVersion(QStringLiteral("//invalid.example/service.exe"), version),
                 FileState::Unavailable);
    }

    void statusComparesOnlyValidRecords() {
        using LocalAccessCode::State;
        using ServiceStatus::Sync;
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QDir dir(tmp.path());
        const auto file = dir.filePath("UltraDesktop/access-code.bin");
        AccessSettings current;
        current.mode = Mode::AccessCode;
        current.port = 5921;
        copyField(current.appSecret.password, L"abcdefgh2345");
        const auto saved = current;
        const auto readSync = [&] { return compareRecord(current, readLocalRecord(dir.filePath("UltraDesktop"))); };
        QCOMPARE(readSync(), Sync::MissingRecord);
        QVERIFY(!dir.exists("UltraDesktop"));
        QCOMPARE(readLocalRecord("//invalid.example/profile").state, State::PermissionDenied);
        QCOMPARE(readConsoleRecord({1, L"fixture", Console::Locked, 2}).state, State::PermissionDenied);
        QVERIFY(dir.mkdir("UltraDesktop"));
        for (const auto& record : {"Aabcdefgh2345", "Pabcdefgh2345", "Aabcdefgh2346", "Pabcdefgh2346",
                                   "unknown", "A", "A   ", "AExampleCode2", "Pshort"}) {
            const auto encrypted = PasswordCrypto::seal(LocalAccessCode::Purpose, QString::fromLatin1(record)).toLatin1();
            QVERIFY(!encrypted.isEmpty());
            QFile disk(file);
            QVERIFY(disk.open(QIODevice::WriteOnly));
            QCOMPARE(disk.write(encrypted), encrypted.size());
            disk.close();
            const auto text = QByteArray(record);
            const auto expected = text.endsWith("abcdefgh2345") ? Sync::Match
                                : text.endsWith("abcdefgh2346") ? Sync::Different : Sync::InvalidRecord;
            QCOMPARE(readSync(), expected);
            QVERIFY(disk.open(QIODevice::ReadOnly));
            QVERIFY(disk.readAll() == encrypted);
        }
        QFile broken(file);
        QVERIFY(broken.open(QIODevice::WriteOnly));
        QVERIFY(broken.write("invalid") > 0);
        broken.close();
        QCOMPARE(readSync(), Sync::InvalidRecord);
        QVERIFY(!std::memcmp(saved.appSecret.password, current.appSecret.password, sizeof(current.appSecret.password)));
        QCOMPARE(current.port, saved.port);
        QCOMPARE(compareRecord({}, {State::Available, "Aabcdefgh2345"}), Sync::NotConfigured);
        QCOMPARE(compareRecord(current, {State::PermissionDenied, {}}), Sync::Denied);
        QCOMPARE(compareRecord(current, {State::ReadError, {}}), Sync::InvalidRecord);
        QCOMPARE(compareRecord(current, {State::Available, QString(258, 'A')}), Sync::InvalidRecord);
        QCOMPARE(compareRecord(current, {State::Available, QStringLiteral("Aabc\0xyz")}), Sync::InvalidRecord);
    }

    void statusRejectsUnverifiedReplies() {
        using namespace ServiceStatus;
        const auto version = QStringLiteral("5.1.3");
        const auto good = describe(version, Sync::Different, 6143);
        QCOMPARE(parse(good).version, version);
        QCOMPARE(parse(good).port, quint16(6143));
        QCOMPARE(parse(good).sync, Sync::Different);
        QVERIFY(ServiceHealth::version(good).isEmpty());
        QCOMPARE(parse(ServiceHealth::describe(version, 1, 1)).sync, Sync::Unknown);
        for (int i = 0; i < 10; ++i) {
            auto reply = good;
            switch (i) {
            case 0: reply.error = ERROR_ACCESS_DENIED; break;
            case 1: reply.nonce ^= 1ULL << 24; break;
            case 2: reply.nonce |= 0xff0000; break;
            case 3: reply.server[2] = 'x'; break;
            case 4: reply.server[31] = 'x'; break;
            case 5: reply.device[31] = 1; break;
            case 6: reply.secret.password[65] = 'x'; break;
            case 7: reply.account[0] = 'x'; break;
            case 8: reply.sid[0] = 'x'; break;
            case 9: reply = describe(version, Sync::Denied, 5921); break;
            }
            const auto invalid = parse(reply);
            QVERIFY(invalid.version.isEmpty());
            QCOMPARE(invalid.port, quint16{});
            QCOMPARE(invalid.sync, Sync::Unknown);
        }
    }

    void serviceHealthChecksUpdateAndListener() {
        const auto embedded = QStringLiteral("4.0.1");
        const auto fresh = ServiceHealth::describe(embedded, 0, 0);
        QVERIFY(ServiceHealth::matchesUpdate(fresh, embedded, embedded));
        QVERIFY(!fresh.device[0] && !fresh.account[0] && !fresh.sid[0] && !fresh.secret.password[0]);

        const auto listening = ServiceHealth::describe(embedded, 5921, 5921);
        QVERIFY(ServiceHealth::matchesUpdate(listening, embedded, embedded));
        QVERIFY(!ServiceHealth::matchesUpdate(listening, embedded, QStringLiteral("4.0.0")));
        QVERIFY(!ServiceHealth::matchesUpdate(listening, embedded, {}));
        const auto newer = ServiceHealth::describe(QStringLiteral("4.10.0"), 5921, 5921);
        QCOMPARE(ServiceHealth::version(newer), QStringLiteral("4.10.0"));
        QVERIFY(!ServiceHealth::matchesUpdate(newer, embedded, embedded));

        for (const auto port : {quint16{0}, quint16{5922}}) {
            const auto unavailable = ServiceHealth::describe(embedded, 5921, port);
            QCOMPARE(unavailable.error, DWORD(ERROR_NOT_READY));
            QCOMPARE(ServiceHealth::version(unavailable), embedded);
            QVERIFY(!ServiceHealth::matchesUpdate(unavailable, embedded, embedded));
        }
    }

    void serviceHealthRejectsLegacyOrMalformedReplies() {
        const auto expected = QStringLiteral("4.0.1");
        const auto good = ServiceHealth::describe(expected, 5921, 5921);
        Reply reply;
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        reply = good;
        reply.nonce = 5921; // 旧版的监听器状态没有能力标识。
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        reply = good;
        reply.nonce ^= 1; // 协议版本不同。
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        reply = good;
        reply.error = ERROR_ACCESS_DENIED;
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        reply = good;
        reply.server[2] = 'x';
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        reply = good;
        reply.server[6] = 'x'; // 合法版本和 NUL 后不能携带其他数据。
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        std::memset(reply.server, '1', sizeof(reply.server));
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        QVERIFY(ServiceHealth::version(ServiceHealth::describe(QStringLiteral("4.01.0"), 0, 0)).isEmpty());
    }

    void isolatedPipeRoundTrip() {
        // 仅使用本进程的随机管道和合成消息，不访问实际登录服务。
        Handle token;
        QVERIFY(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value));
        const auto sid = tokenSid(token.value);
        QVERIFY(!sid.empty());
        auto name = LR"(\\.\pipe\UltraDesktop.Test.)"
            + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdWString();
        Pipe server;
        QVERIFY(server.open(name.c_str(), L"D:P(A;;GA;;;" + sid + L")", 16384));
        struct PipeCase {
            Command command;
            std::uint64_t nonce;
            DWORD expected;
        };
        constexpr std::uint64_t frameToken = 0xa501000000000123ull;
        constexpr PipeCase cases[] = {
            {Command::Query, PreviewQuery, ERROR_MORE_DATA},
            {Command::Query, 0, ERROR_ACCESS_DENIED},
            {static_cast<Command>(6), PreviewQuery, ERROR_ACCESS_DENIED}, // 已废弃的凭据兑换指令
            {Command::Inspect, 0, ERROR_SUCCESS}
        };
        for (const auto& item : cases) {
            Handle client(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
            QVERIFY(client);
            QTRY_VERIFY_WITH_TIMEOUT(server.ready(), 1000);
            Request request, received;
            request.command = item.command;
            request.nonce = item.nonce;
            QVERIFY(transfer(client.value, true, &request, sizeof(request), 500));
            QVERIFY(transfer(server.handle.value, false, &received, sizeof(received), 500));
            QCOMPARE(received.version, ProtocolVersion);
            QCOMPARE(received.command, item.command);
            QCOMPARE(received.nonce, item.nonce);
            QVERIFY(!received.appSecret.password[0] && !received.port && !received.reserved[0]);
            Reply reply, response;
            if (received.command == Command::Inspect) {
                reply = ServiceStatus::describe(QStringLiteral("5.1.2"), ServiceStatus::Sync::Match, 6123);
            } else if (received.command == Command::Query && received.nonce == PreviewQuery) {
                // 模拟已核准的预览应答。帧标识由服务分配，与请求标识独立。
                reply.error = ERROR_MORE_DATA;
                reply.nonce = frameToken;
            }
            QVERIFY(transfer(server.handle.value, true, &reply, sizeof(reply), 500));
            QVERIFY(transfer(client.value, false, &response, sizeof(response), 500));
            QCOMPARE(response.error, item.expected);
            QVERIFY(!response.sid[0] && !response.account[0] && !response.secret.password[0]);
            if (item.command == Command::Inspect) {
                const auto result = ServiceStatus::parse(response);
                QCOMPARE(result.sync, ServiceStatus::Sync::Match);
                QCOMPARE(result.port, quint16(6123));
            } else {
                QCOMPARE(response.nonce, item.expected == ERROR_MORE_DATA ? frameToken : 0ull);
                QVERIFY(ServiceStatus::parse(response).version.isEmpty());
            }
            client.reset();
            QVERIFY(DisconnectNamedPipe(server.handle.value));
            QVERIFY(server.accept());
        }
    }

    void providerWithoutRegistration() {
        QLibrary library(QString::fromUtf8(UD_PROVIDER_PATH));
        QVERIFY2(library.load(), qPrintable(library.errorString()));
        using Factory = HRESULT (STDAPICALLTYPE *)(REFCLSID, REFIID, void**);
        using CanUnload = HRESULT (STDAPICALLTYPE *)();
        auto factory = std::bit_cast<Factory>(library.resolve("DllGetClassObject"));
        auto unload = std::bit_cast<CanUnload>(library.resolve("DllCanUnloadNow"));
        QVERIFY(factory && unload);
        CLSID id{};
        QCOMPARE(CLSIDFromString(ProviderGuid, &id), S_OK);
        IClassFactory* object{};
        QCOMPARE(factory(id, IID_PPV_ARGS(&object)), S_OK);
        ICredentialProvider* provider{};
        QCOMPARE(object->CreateInstance(nullptr, IID_PPV_ARGS(&provider)), S_OK);
        object->Release();
        QCOMPARE(unload(), S_FALSE);
        QCOMPARE(provider->SetUsageScenario(CPUS_CREDUI, 0), E_NOTIMPL);
        // 不注册组件，也不调用 Advise。枚举只返回空列表，不连接服务或启动预览。
        for (auto usage : {CPUS_LOGON, CPUS_UNLOCK_WORKSTATION}) {
            QCOMPARE(provider->SetUsageScenario(usage, 0), S_OK);
            const CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION empty{};
            QCOMPARE(provider->SetSerialization(&empty), E_NOTIMPL);
            DWORD fields = 1, count = 1, selected = 0;
            BOOL automatic = TRUE;
            QCOMPARE(provider->GetFieldDescriptorCount(&fields), S_OK);
            QCOMPARE(fields, 0u);
            QCOMPARE(provider->GetCredentialCount(&count, &selected, &automatic), S_OK);
            QCOMPARE(count, 0u);
            QCOMPARE(selected, DWORD(CREDENTIAL_PROVIDER_NO_DEFAULT));
            QCOMPARE(automatic, FALSE);
            auto* field = reinterpret_cast<CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR*>(provider);
            QCOMPARE(provider->GetFieldDescriptorAt(0, &field), E_INVALIDARG);
            QVERIFY(!field);
            auto* credential = reinterpret_cast<ICredentialProviderCredential*>(provider);
            QCOMPARE(provider->GetCredentialAt(0, &credential), E_INVALIDARG);
            QVERIFY(!credential);
        }
        provider->Release();
        QCOMPARE(unload(), S_OK);
        QVERIFY(library.unload());
    }

    void signInTargetRequiresAuthorizedConsole() {
        const Target locked{3, L"test", Console::Locked, 99};
        const Target signedOut{3, {}, Console::SignedOut, 0};
        QVERIFY(signInTarget(locked, true));
        QVERIFY(!signInTarget(locked, false));
        QVERIFY(signInTarget(signedOut, false));
        QVERIFY(!signInTarget({3, L"stale", Console::SignedOut, 0}, true));
        QVERIFY(!signInTarget({3, {}, Console::Locked, 99}, true));
        QVERIFY(!signInTarget({3, L"test", Console::Locked, 0}, true));
        for (const auto session : {0u, UINT32_MAX}) {
            QVERIFY(!signInTarget({session, L"test", Console::Locked, 99}, true));
            QVERIFY(!signInTarget({session, {}, Console::SignedOut, 0}, false));
        }
        for (const auto state : {Console::Unavailable, Console::Unlocked})
            QVERIFY(!signInTarget({3, L"test", state, 99}, true));
    }

    void followCurrentConsole_data() {
        QTest::addColumn<quint32>("session");
        QTest::addColumn<qint64>("logonTime");
        QTest::addColumn<bool>("foreignUser");
        QTest::addColumn<bool>("allowed");
        QTest::newRow("original-session") << 1u << qint64(100) << false << true;
        QTest::newRow("new-console-session") << 4u << qint64(200) << false << true;
        QTest::newRow("reused-id-new-logon") << 1u << qint64(200) << false << true;
        QTest::newRow("different-user-original-id") << 1u << qint64(100) << true << false;
        QTest::newRow("different-user-new-id") << 4u << qint64(200) << true << false;
    }
    void followCurrentConsole() {
        QFETCH(quint32, session);
        QFETCH(qint64, logonTime);
        QFETCH(bool, foreignUser);
        QFETCH(bool, allowed);
        AccessSettings settings;
        settings.mode = Mode::AccessCode;
        const auto grant = desktopGrantFor(L"alice");
        memcpy(settings.desktopGrant, grant.constData(), sizeof(settings.desktopGrant));
        WTSINFOEX_LEVEL1_W info{};
        info.SessionId = session;
        info.SessionState = WTSActive;
        info.SessionFlags = WTS_SESSIONSTATE_UNLOCK;
        info.LogonTime.QuadPart = logonTime;
        const auto current = ConsoleDetail::snapshot(session, session, info, session,
                                                     foreignUser ? L"bob" : L"alice");
        QVERIFY(current.isUnlockedConsole());
        const Target original{1, L"alice", Console::Unlocked, 100};
        // 新桌面可授权，但旧采集/输入通道只匹配原来那次登录。
        QCOMPARE(current == original, !foreignUser && session == 1 && logonTime == 100);
        for (DWORD restricted : {0u, 1u}) {
            settings.viewOnly = restricted;
            QCOMPARE(permitsDesktop(settings, current), allowed);
            QVERIFY(!permitsDesktop(settings, {session, L"alice", Console::Locked, 100}));
            QVERIFY(!permitsDesktop(settings, {session, {}, Console::SignedOut, 0}));
            QVERIFY(!permitsDesktop(settings, {}));
        }
        settings.mode = Mode::None;
        QVERIFY(!permitsDesktop(settings, current));
        QCOMPARE(QByteArray(reinterpret_cast<const char*>(settings.desktopGrant), 32), grant);
    }
    void consoleTransitionsDoNotReuseAnUnlockedTarget() {
        WTSINFOEX_LEVEL1_W info{};
        info.SessionId = 4;
        info.SessionState = WTSConnected;
        info.SessionFlags = WTS_SESSIONSTATE_LOCK;
        const auto read = [&info](DWORD attached, DWORD token, const std::wstring& sid) {
            return ConsoleDetail::snapshot(4, attached, info, token, sid).state;
        };
        QCOMPARE(read(4, 0, {}), Console::SignedOut);
        info.UserName[0] = L'x';
        QCOMPARE(read(4, 0, {}), Console::Unavailable);
        QCOMPARE(read(4, 4, L"alice"), Console::Unavailable);
        info.LogonTime.QuadPart = 300;
        QCOMPARE(read(4, 4, L"alice"), Console::Locked);
        info.SessionFlags = WTS_SESSIONSTATE_UNLOCK;
        QCOMPARE(read(4, 4, L"alice"), Console::Unavailable);
        info.SessionState = WTSActive;
        QCOMPARE(read(4, 4, L"alice"), Console::Unlocked);
        QCOMPARE(read(MAXDWORD, 4, L"alice"), Console::Unavailable);
        QCOMPARE(read(1, 4, L"alice"), Console::Unavailable);
        QCOMPARE(read(4, 1, L"alice"), Console::Unavailable);
        QCOMPARE(read(4, 4, {}), Console::Unavailable);
        info.SessionState = WTSDisconnected;
        QCOMPARE(read(4, 4, L"alice"), Console::Unavailable);
        info.SessionState = WTSActive;
        info.LogonTime.QuadPart = -1;
        QCOMPARE(read(4, 4, L"alice"), Console::Unavailable);
    }
    void consolePreviewWithDisconnectedRdp() {
        const Target empty{4, {}, Console::SignedOut, 0};
        AccessSettings policy;
        policy.mode = Mode::AccessCode;
        QVERIFY(!previewTarget(policy, empty));
        const auto grant = desktopGrantFor(L"alice");
        memcpy(policy.desktopGrant, grant.constData(), sizeof(policy.desktopGrant));
        QVERIFY(previewTarget(policy, empty));
        QVERIFY(previewTarget(policy, {1, L"alice", Console::Locked, 100}));
        QVERIFY(!previewTarget(policy, {1, L"bob", Console::Locked, 100}));
        QVERIFY(!previewTarget(policy, {1, L"alice", Console::Unlocked, 100}));
        WTS_SESSION_INFOW rows[] = {{0, nullptr, WTSDisconnected}, {4, nullptr, WTSConnected},
                                    {1, nullptr, WTSDisconnected}, {65536, nullptr, WTSListen}};
        const auto safe = [&](DWORD authorized) {
            return previewSessionsSafe(empty, rows, 4, [authorized](DWORD id) { return id == authorized; });
        };
        QVERIFY(safe(1));
        QVERIFY(!safe(2));
        for (const auto state : {WTSActive, WTSConnected, WTSConnectQuery, WTSDown}) {
            rows[2].State = state;
            QVERIFY(!safe(1));
        }
        rows[2].State = WTSDisconnected;
        rows[1].SessionId = 2;
        QVERIFY(!safe(1));
        rows[1].SessionId = 4;
        rows[1].State = WTSDisconnected;
        QVERIFY(!safe(1));
    }

    void policy() {
        for (auto auth : {Authentication::Refused, Authentication::LocalConsole, Authentication::CodeVerified}) {
            for (bool initiated : {false, true}) {
                for (bool readOnly : {false, true}) {
                    const Access access{auth, true, readOnly, initiated};
                    QCOMPARE(access.mayView(), auth != Authentication::Refused);
                    QCOMPARE(access.mayControl(), access.mayView() && !readOnly);
                    QCOMPARE(access.mayPreview(), auth == Authentication::CodeVerified && initiated);
                }
            }
        }
    }
    void authenticationThrottle() {
        LoginThrottle throttle;
        const auto now = std::chrono::steady_clock::now();
        for (int i = 1; i < SecurityConstants::MaxAuthFailures; ++i)
            QVERIFY(throttle.allow(false, now));
        QVERIFY(!throttle.allow(false, now));
        QVERIFY(!throttle.allow(true, now));
        QVERIFY(throttle.allow(true, now + std::chrono::milliseconds(SecurityConstants::AuthMaxDelayMs)));
    }

    void accessCodeRequired() {
        AccessSettings current, next;
        Request request;
        request.command = Command::SyncAccess;
        request.mode = Mode::AccessCode;
        request.port = 5921;
        QCOMPARE(compareAccess(current, request), DWORD(ERROR_NOT_FOUND));
        for (const auto* invalid : {L"", L" \t", L"\u3000\u3000", L"abcdefgh234", L"abcdefgh23456",
                                    L"Abcdefgh2345", L"abcdefgh234l", L"abcdefgh2340", L"abcdefgh2341",
                                    L"abcdefgh234!", L"abcdefghijkm", L"234567892345", L" abcdefg2345"}) {
            request.appSecret = {};
            copyField(request.appSecret.password, invalid);
            QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_INVALID_PARAMETER));
        }
        request.appSecret = {};
        copyField(request.appSecret.password, L"abcdefgh2345");
        QCOMPARE(prepareAccess(current, request, current), DWORD(ERROR_SUCCESS));
        QCOMPARE(compareAccess(current, request), DWORD(ERROR_SUCCESS));
        current.viewOnly = true;
        current.desktopGrant[0] = 41;
        request.device[0] = 9;
        request.port = 5922;

        // 已配置后，旧版同步和首次初始化都不能换码，拒绝时保留原输出。
        request.appSecret.password[1] = L'c';
        QCOMPARE(compareAccess(current, request), DWORD(ERROR_REVISION_MISMATCH));
        next.mode = Mode::AccessCode;
        next.port = 6000;
        copyField(next.appSecret.password, L"Untouched");
        next.desktopGrant[0] = 7;
        const auto saved = next;
        for (const auto nonce : {0u, 1u}) {
            request.nonce = nonce;
            QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_REVISION_MISMATCH));
            QCOMPARE(next.version, saved.version);
            QCOMPARE(next.mode, saved.mode);
            QCOMPARE(next.port, saved.port);
            QCOMPARE(next.viewOnly, saved.viewOnly);
            QVERIFY(!std::memcmp(next.desktopGrant, saved.desktopGrant, sizeof(next.desktopGrant)));
            QVERIFY(!std::memcmp(next.appSecret.password, saved.appSecret.password, sizeof(next.appSecret.password)));
        }
        request.appSecret.password[1] = L'b';
        request.nonce = 1;
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_REVISION_MISMATCH));
        request.nonce = 0;
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_SUCCESS));
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_SUCCESS));
        QCOMPARE(next.port, request.port);
        QCOMPARE(next.viewOnly, current.viewOnly);
        QVERIFY(!std::memcmp(next.desktopGrant, current.desktopGrant, sizeof(next.desktopGrant)));
        request.mode = Mode::Pending;
        request.appSecret = {};
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_INVALID_PARAMETER));
        request.mode = Mode::AccessCode;
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_INVALID_PARAMETER));
        QCOMPARE(next.appSecret.password[1], L'b');
        request.appSecret.password[1] = L'x'; // 内嵌 NUL
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_INVALID_PARAMETER));
        request.appSecret.password[0] = wchar_t(0xd800);
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_INVALID_PARAMETER));
        std::fill_n(request.appSecret.password, 257, L'x');
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_INVALID_PARAMETER));
        request.appSecret.password[256] = 0;
        request.nonce = 1;
        QCOMPARE(prepareAccess({}, request, next), DWORD(ERROR_INVALID_PARAMETER));
        copyField(request.appSecret.password, L"abcdefgh2345");
        QCOMPARE(prepareAccess({}, request, next), DWORD(ERROR_SUCCESS));
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_SUCCESS));
        next.version += 1;
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_INVALID_DATA));
    }

    void upgradeAccessSettings() {
        AccessSettings next;
        LegacyAccessSettings legacy;
        legacy.port = 5921;
        legacy.mode = 1;
        legacy.device[0] = 45;
        legacy.desktopGrant[0] = 61;
        legacy.viewOnly = true;
        QVERIFY(migrateAccess(legacy, next));
        QCOMPARE(next.mode, Mode::Pending);
        QVERIFY(next.viewOnly && !next.desktopGrant[0]);
        Request request;
        request.command = Command::SyncAccess;
        request.mode = Mode::AccessCode;
        request.port = 5921;
        copyField(request.appSecret.password, L"abcdefgh2345");
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_NOT_FOUND));
        request.nonce = 1;
        QCOMPARE(prepareAccess(next, request, next), DWORD(ERROR_SUCCESS));
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_SUCCESS));
        copyField(legacy.appUser, L"old-user");
        QVERIFY(!migrateAccess(legacy, next));
        legacy.mode = 2;
        QVERIFY(!migrateAccess(legacy, next));
        copyField(legacy.appSecret.password, L"   ");
        QVERIFY(!migrateAccess(legacy, next));
        copyField(legacy.appSecret.password, L"old-code");
        QVERIFY(migrateAccess(legacy, next));
        QCOMPARE(next.mode, Mode::AccessCode);
        QVERIFY(needsAccessMigration(next));
        QVERIFY(!validSettings(next));
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_REVISION_MISMATCH));
        request.nonce = 0;
        QCOMPARE(prepareAccess(next, request, next), DWORD(ERROR_REVISION_MISMATCH));
        QCOMPARE(next.port, legacy.port);
        QCOMPARE(wcscmp(next.appSecret.password, L"old-code"), 0);
        QVERIFY(next.viewOnly && !next.desktopGrant[0]);
        const QByteArray device(reinterpret_cast<const char*>(legacy.device), sizeof(legacy.device));
        const auto previous = QCryptographicHash::hash(device + "test-user", QCryptographicHash::Sha256);
        memcpy(legacy.desktopGrant, previous.constData(), sizeof(legacy.desktopGrant));
        LegacyDesktopGrant grant;
        QVERIFY(migrateAccess(legacy, next, &grant));
        QVERIFY(grant.pending);
        QVERIFY(!grant.permits({})); // 服务先于用户启动
        QVERIFY(!grant.permits({}, true));
        QVERIFY(!grant.permits(L"other-user"));
        QVERIFY(!grant.permits(L"other-user", true));
        QVERIFY(grant.permits(L"test-user")); // 用户本地登录后，不必先启动 GUI
        QVERIFY(grant.permits(L"test-user", true));
        QCOMPARE(QByteArray(reinterpret_cast<const char*>(next.desktopGrant), 32), QByteArray(32, 0));
        std::fill_n(legacy.device, 32, BYTE{});
        std::fill_n(legacy.desktopGrant, 32, BYTE{});
        QVERIFY(migrateAccess(legacy, next, &grant));
        QVERIFY(!grant.permits(L"test-user"));
        QVERIFY(grant.permits(L"test-user", true));
        // 只有旧版 DPAPI 记录允许完整的 Debug CRT 填充，新协议消息仍要求全零。
        std::fill_n(legacy.appUser + 9, 129 - 9, wchar_t(0xfefe));
        std::fill_n(legacy.appSecret.password + 9, 257 - 9, wchar_t(0xfefe));
        QVERIFY(migrateAccess(legacy, next));
        QVERIFY(!next.appSecret.password[9]);
        request.appSecret = legacy.appSecret;
        QCOMPARE(prepareAccess(next, request, next), DWORD(ERROR_INVALID_PARAMETER));
        legacy.appSecret.password[10] = L'x';
        QVERIFY(!migrateAccess(legacy, next));
        legacy.version += 1;
        QVERIFY(!migrateAccess(legacy, next));
    }

    void migrateAccessOnVerifiedAttach() {
        using LocalAccessCode::State;
        const Target caller{1, L"test-user", Console::Unlocked, 2};
        AccessSettings current;
        current.mode = Mode::AccessCode;
        current.port = 6500;
        current.viewOnly = 1;
        copyField(current.appSecret.password, L"Abcdefgh2345");
        const auto desktop = desktopGrantFor(caller.sid);
        std::memcpy(current.desktopGrant, desktop.constData(), sizeof(current.desktopGrant));
        QVERIFY(needsAccessMigration(current));
        QVERIFY(!validSettings(current));
        Request request;
        request.command = Command::Attach;
        request.mode = Mode::AccessCode;
        request.nonce = 1;
        request.port = 5921;
        request.appSecret = current.appSecret;
        QCOMPARE(compareAccess(current, request), DWORD(ERROR_REVISION_MISMATCH));
        copyField(request.appSecret.password, L"abcdefgh2345");
        const auto proof = LocalAccessCode::migrationProof("Abcdefgh2345", "abcdefgh2345");
        QCOMPARE(proof.size(), 32);
        QTemporaryDir root;
        QVERIFY(root.isValid() && QDir(root.path()).mkdir("UltraDesktop"));
        QFile file(root.filePath("UltraDesktop/access-code.bin"));
        const auto encrypted = PasswordCrypto::seal(LocalAccessCode::Purpose,
            QStringLiteral("Mabcdefgh2345") + QString::fromLatin1(proof.toHex())).toLatin1();
        QVERIFY(!encrypted.isEmpty() && file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(encrypted), encrypted.size());
        file.close();
        const auto local = readLocalRecord(root.filePath("UltraDesktop"));
        QCOMPARE(local.state, State::Available);
        QVERIFY(!local.recovery && local.migrationProof == proof);
        AccessSettings next;
        auto invalid = local;
        invalid.migrationProof[0] ^= 1;
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, invalid, next), DWORD(ERROR_REVISION_MISMATCH));
        invalid.migrationProof = LocalAccessCode::migrationProof("Abcdefgh2345", "abcdefgh2346");
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, invalid, next), DWORD(ERROR_REVISION_MISMATCH));
        invalid = local;
        invalid.record = "Pabcdefgh2346";
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, invalid, next), DWORD(ERROR_REVISION_MISMATCH));
        invalid = local;
        invalid.migrationProof.clear();
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, invalid, next), DWORD(ERROR_REVISION_MISMATCH));
        invalid = local;
        invalid.recovery = true;
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, invalid, next), DWORD(ERROR_REVISION_MISMATCH));
        auto other = caller;
        other.sid = L"other";
        QCOMPARE(prepareAccessReplacement(current, {}, other, request, local, next), DWORD(ERROR_ACCESS_DENIED));
        request.nonce = 0;
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_INVALID_PARAMETER));
        request.command = Command::SyncAccess;
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_REVISION_MISMATCH));
        request.nonce = 1;
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_REVISION_MISMATCH));
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_INVALID_PARAMETER));
        QCOMPARE(next.mode, Mode::None);
        request.command = Command::Attach;
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_SUCCESS));
        QVERIFY(validSettings(next) && !needsAccessMigration(next));
        QCOMPARE(next.port, current.port);
        QCOMPARE(next.viewOnly, current.viewOnly);
        QVERIFY(!std::memcmp(next.desktopGrant, current.desktopGrant, sizeof(current.desktopGrant)));
        // 上一次确认丢失，重启后只需同码比对，不能用同一证明再次迁移。
        QCOMPARE(compareRecord(next, readLocalRecord(root.filePath("UltraDesktop"))), ServiceStatus::Sync::Match);
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_SUCCESS));
        QCOMPARE(prepareAccessReplacement(next, {}, caller, request, local, next), DWORD(ERROR_REVISION_MISMATCH));
        copyField(request.appSecret.password, L"abcdefgh2346");
        const LocalAccessCode::Result change{State::Available, "Pabcdefgh2346",
            LocalAccessCode::migrationProof("abcdefgh2345", "abcdefgh2346")};
        QCOMPARE(prepareAccessReplacement(next, {}, caller, request, change, next), DWORD(ERROR_REVISION_MISMATCH));
        QCOMPARE(wcscmp(next.appSecret.password, L"abcdefgh2345"), 0);
    }

    void recoverOnlyForOriginalDesktop() {
        using LocalAccessCode::State;
        const Target caller{1, L"test-user", Console::Unlocked, 2};
        AccessSettings current, next;
        current.mode = Mode::AccessCode;
        current.port = 6500;
        current.viewOnly = 1;
        copyField(current.appSecret.password, L"abcdefgh2345");
        Request request;
        request.command = Command::Attach;
        request.mode = Mode::AccessCode;
        request.port = 5921;
        request.nonce = 1;
        copyField(request.appSecret.password, L"abcdefgh2346");
        const LocalAccessCode::Result local{State::Available, "Pabcdefgh2346", {}, true};
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_ACCESS_DENIED));
        const auto desktop = desktopGrantFor(caller.sid);
        std::memcpy(current.desktopGrant, desktop.constData(), sizeof(current.desktopGrant));
        auto other = caller;
        other.sid = L"other";
        QCOMPARE(prepareAccessReplacement(current, {}, other, request, local, next), DWORD(ERROR_ACCESS_DENIED));
        auto locked = caller;
        locked.state = Console::Locked;
        QCOMPARE(prepareAccessReplacement(current, {}, locked, request, local, next), DWORD(ERROR_ACCESS_DENIED));
        for (const auto& invalid : {
                LocalAccessCode::Result{State::Available, "Pabcdefgh2346"},
                LocalAccessCode::Result{State::Available, "Aabcdefgh2346", {}, true},
                LocalAccessCode::Result{State::Available, "Pabcdefgh2347", {}, true},
                LocalAccessCode::Result{State::Available, "Pabcdefgh2346", QByteArray(32, 'x'), true},
                LocalAccessCode::Result{State::PermissionDenied, {}, {}, true},
                LocalAccessCode::Result{State::DecryptionFailed, {}, {}, true}}) {
            QCOMPARE(prepareAccessReplacement(current, {}, caller, request, invalid, next), DWORD(ERROR_REVISION_MISMATCH));
        }
        request.nonce = 0;
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_INVALID_PARAMETER));
        request.nonce = 1;
        request.appSecret.password[16] = L'x';
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_INVALID_PARAMETER));
        request.appSecret.password[16] = 0;
        QCOMPARE(next.mode, Mode::None);
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_SUCCESS));
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_SUCCESS));
        QCOMPARE(next.port, current.port);
        QCOMPARE(next.viewOnly, current.viewOnly);
        QVERIFY(!std::memcmp(next.desktopGrant, current.desktopGrant, sizeof(current.desktopGrant)));
        // v2 两个空摘要只能用于原码匹配，不能作为恢复授权。
        LegacyDesktopGrant legacy;
        legacy.pending = true;
        std::fill_n(current.desktopGrant, 32, BYTE{});
        copyField(current.appSecret.password, L"old-code");
        QCOMPARE(prepareAccessReplacement(current, legacy, caller, request, local, next), DWORD(ERROR_ACCESS_DENIED));
        legacy.device[0] = 9;
        const QByteArray device(reinterpret_cast<const char*>(legacy.device), 32);
        const auto previous = QCryptographicHash::hash(device + "test-user", QCryptographicHash::Sha256);
        std::memcpy(legacy.desktopGrant, previous.constData(), sizeof(legacy.desktopGrant));
        QCOMPARE(prepareAccessReplacement(current, legacy, other, request, local, next), DWORD(ERROR_ACCESS_DENIED));
        QCOMPARE(prepareAccessReplacement(current, legacy, caller, request, local, next), DWORD(ERROR_SUCCESS));
        QVERIFY(!std::memcmp(next.desktopGrant, desktop.constData(), sizeof(next.desktopGrant)));
        const LocalAccessCode::Result migration{State::Available, "Pabcdefgh2346",
            LocalAccessCode::migrationProof("old-code", "abcdefgh2346")};
        QCOMPARE(prepareAccessReplacement(current, legacy, caller, request, migration, next), DWORD(ERROR_SUCCESS));
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_SUCCESS));
    }

    void updateProbeExitCodes() {
        // 只注入内存中的健康应答，逐一核对管理脚本使用的进程退出码。
        const auto embedded = QStringLiteral("5.0.0");
        const auto good = ServiceHealth::describe(embedded, 5921, 5921);
        Reply response = good;
        bool received = true;
        int attempts = 0;
        const auto probe = [&](const QString& expected) {
            return static_cast<int>(ServiceHealth::probeUpdate(embedded, expected, [&](Reply& reply) {
                ++attempts;
                reply = response;
                return received;
            }));
        };

        QCOMPARE(probe({}), 2);
        QCOMPARE(probe("5.0"), 2);
        QCOMPARE(probe("5.0.1"), 3);
        QCOMPARE(attempts, 0);
        received = false;
        QCOMPARE(probe(embedded), 4);
        received = true;
        response.nonce ^= 1;
        QCOMPARE(probe(embedded), 5);
        response = good;
        response.error = ERROR_ACCESS_DENIED;
        QCOMPARE(probe(embedded), 5);
        response = ServiceHealth::describe(QStringLiteral("5.0.1"), 5921, 5921);
        QCOMPARE(probe(embedded), 6);
        for (const auto port : {quint16{0}, quint16{5922}}) {
            response = ServiceHealth::describe(embedded, 5921, port);
            QCOMPARE(probe(embedded), 7);
        }
        response = good;
        QCOMPARE(probe(embedded), 0);
        response = ServiceHealth::describe(embedded, 0, 0);
        QCOMPARE(probe(embedded), 0);
    }

    void localAddressScope() {
        QVERIFY(LocalDesktop::isSelfHost(QStringLiteral("127.0.0.1")));
        QVERIFY(LocalDesktop::isSelfHost(QStringLiteral("LOCALHOST")));
        QVERIFY(LocalDesktop::isSelfHost(QStringLiteral("::1")));
        for (const auto* host : {"127.0.0.2", "::ffff:127.0.0.1", "localhost.", "192.168.1.20", "100.80.216.125"})
            QVERIFY(!LocalDesktop::isSelfHost(QString::fromLatin1(host)));
    }

    void localSession_data() {
        QTest::addColumn<bool>("configuredViewOnly");
        QTest::addColumn<bool>("viewOnly");
        QTest::addColumn<bool>("selfHello");
        QTest::addColumn<bool>("compatible");
        QTest::newRow("local-control") << false << false << true << true;
        QTest::newRow("local-view") << false << true << true << true;
        QTest::newRow("local-forced-view") << true << false << true << true;
        QTest::newRow("normal-hello-on-local-route") << false << false << false << true;
        QTest::newRow("local-incompatible-protocol") << false << false << true << false;
    }
    void localSession() {
        QFETCH(bool, configuredViewOnly);
        QFETCH(bool, viewOnly);
        QFETCH(bool, selfHello);
        QFETCH(bool, compatible);
        const auto device = clientIdentity.sslCertificate().digest(QCryptographicHash::Sha256);
        const auto caller = GetCurrentProcessId();
        Handle token;
        QVERIFY(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value));
        DWORD session{};
        QVERIFY(ProcessIdToSessionId(caller, &session));
        Target desktop{session, tokenSid(token.value), Console::Unlocked, 123};
        QVERIFY(desktop.isUnlockedConsole());
        LocalFrontend production;
        QVERIFY(!production.bind(caller, device, desktop)); // 测试程序不是正式前端
        const auto approved = UpdatePolicy::frontendDigest(QCoreApplication::applicationFilePath());
        QCOMPARE(approved.size(), 32);
        const auto nativeImage = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
        QCOMPARE(UpdatePolicy::frontendDigest(nativeImage), approved);
        QVERIFY(UpdatePolicy::frontendDigest(QCoreApplication::applicationDirPath()
                + "/./test_unattended.exe").isEmpty());
        LocalFrontend untrusted(L"test_unattended.exe", QByteArray(32, 'x'));
        QVERIFY(!untrusted.bind(caller, device, desktop));
        LocalFrontend frontend(L"test_unattended.exe", approved);
        auto wrong = desktop;
        wrong.sid = L"different-user";
        QVERIFY(!frontend.bind(caller, device, wrong));
        wrong = desktop;
        ++wrong.session;
        QVERIFY(!frontend.bind(caller, device, wrong));
        wrong = desktop;
        wrong.state = Console::Locked;
        QVERIFY(!frontend.bind(caller, device, wrong));
        QVERIFY(!frontend.bind(caller, QByteArray(32, 0), desktop));
        QVERIFY(frontend.bind(caller, device, desktop));
        QVERIFY(frontend.bind(caller, device, desktop));
        QVERIFY(frontend.matches(caller, device, desktop));
        // 只读查询使用临时校验对象，独立于 GUI 的长期绑定。
        {
            LocalFrontend query(L"test_unattended.exe", approved);
            QVERIFY(query.bind(caller, QByteArray(32, 'q'), desktop));
            QVERIFY(frontend.matches(caller, device, desktop));
        }
        QVERIFY(frontend.matches(caller, device, desktop));

        TcpServer server;
        Peer peer(nullptr);
        QSslSocket client;
        server.setIdentity(serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey());
        QVERIFY(server.startServer(0, QHostAddress::LocalHost));
        auto tls = client.sslConfiguration();
        tls.addCaCertificate(server.sslCertificate());
        client.setSslConfiguration(tls);
        client.setLocalCertificate(clientIdentity.sslCertificate());
        client.setPrivateKey(clientIdentity.sslPrivateKey());
        bool loadedRemoteSettings = false, authorized = false;
        peer.onLocalConnection = [&] { return desktop; };
        peer.onAuthorized = [&] { authorized = true; };
        Request request;
        request.command = Command::LocalSession;
        request.port = server.serverPort();
        QCOMPARE(LocalDesktop::listenerProcessId(server.serverPort()), GetCurrentProcessId());
        memcpy(request.device, device.constData(), sizeof(request.device));
        connect(&server, &TcpServer::newClientConnection, &peer, [&](qintptr fd) {
            QVERIFY(peer.start(fd, server.sslCertificate(), server.sslPrivateKey(),
                               [&](AccessSettings&) { loadedRemoteSettings = true; return false; }));
            QVERIFY(peer.isLocal());
            request.nonce = peer.peerPort();
            QCOMPARE(peer.authorizeLocal(frontend, caller, request, desktop, configuredViewOnly),
                     DWORD(ERROR_RETRY));
        });
        client.connectToHostEncrypted(QStringLiteral("127.0.0.1"), server.serverPort());
        QTRY_VERIFY_WITH_TIMEOUT(peer.isEncrypted() && client.isEncrypted(), 5000);
        QCOMPARE(request.nonce, client.localPort());
        QCOMPARE(LocalDesktop::peerProcessId(peer), caller);
        QVERIFY(!peer.access.mayView());
        QVERIFY(!loadedRemoteSettings);

        const auto verify = [&] { return peer.authorizeLocal(frontend, caller, request, desktop, configuredViewOnly); };
        QCOMPARE(peer.authorizeLocal(frontend, caller + 1, request, desktop, configuredViewOnly),
                 DWORD(ERROR_ACCESS_DENIED));
        ++request.port;
        QCOMPARE(verify(), DWORD(ERROR_ACCESS_DENIED));
        --request.port;
        ++request.nonce;
        QCOMPARE(verify(), DWORD(ERROR_ACCESS_DENIED));
        --request.nonce;
        request.device[0] ^= 1;
        QCOMPARE(verify(), DWORD(ERROR_ACCESS_DENIED));
        // 来自正确前端的声明仍须匹配当前套接字实际证书。
        const QByteArray mismatch(reinterpret_cast<const char*>(request.device), 32);
        QVERIFY(!frontend.bind(caller, mismatch, desktop));
        LocalFrontend restarted(L"test_unattended.exe", approved);
        QVERIFY(restarted.bind(caller, mismatch, desktop));
        QCOMPARE(peer.authorizeLocal(restarted, caller, request, desktop, configuredViewOnly),
                 DWORD(ERROR_ACCESS_DENIED));
        request.device[0] ^= 1;
        QVERIFY(frontend.matches(caller, device, desktop));
        desktop.state = Console::Locked;
        QCOMPARE(verify(), DWORD(ERROR_ACCESS_DENIED));
        desktop.state = Console::Unlocked;
        ++desktop.logonTime;
        QCOMPARE(verify(), DWORD(ERROR_ACCESS_DENIED));
        --desktop.logonTime;
        QVERIFY(!authorized && !peer.access.mayView() && !client.bytesAvailable());
        QCOMPARE(verify(), DWORD(ERROR_SUCCESS));
        QCOMPARE(verify(), DWORD(ERROR_ACCESS_DENIED));
        QVERIFY(!authorized && !peer.access.mayView());
        VersionExchange hello;
        if (selfHello) hello.clientName = QString::fromLatin1(ProtocolConstants::SelfClientName);
        if (!compatible) ++hello.rdcp.version;
        hello.appVersion = QCoreApplication::applicationVersion();
        hello.viewOnly = viewOnly;
        hello.userInitiated = true;
        client.write(Protocol::createMessage(MessageType::VERSION_EXCHANGE, hello));
        if (!selfHello || !compatible) {
            QTRY_COMPARE_WITH_TIMEOUT(peer.state(), QAbstractSocket::UnconnectedState, 3000);
            QVERIFY(!authorized && !peer.access.mayView());
            return;
        }
        QTRY_VERIFY_WITH_TIMEOUT(authorized, 3000);
        QVERIFY(!peer.access.mayPreview());
        QVERIFY(!peer.nativeSignIn());
        QVERIFY(!peer.presentSignIn(QByteArrayLiteral("local preview denied")));
        QCOMPARE(peer.access.authentication, Authentication::LocalConsole);
        QCOMPARE(peer.access.mayControl(), !configuredViewOnly && !viewOnly);
        QVERIFY(peer.desktopAllowed(frontend, desktop, false));
        desktop.state = Console::Locked;
        QVERIFY(!peer.desktopAllowed(frontend, desktop, true));
        desktop.state = Console::Unlocked;
        ++desktop.session;
        QVERIFY(!peer.desktopAllowed(frontend, desktop, true));
        --desktop.session;
        desktop.sid = L"different-user";
        QVERIFY(!peer.desktopAllowed(frontend, desktop, true));
        QVERIFY(!loadedRemoteSettings);
        client.abort();
        peer.abort();
    }

    void desktopClient_data() {
        QTest::addColumn<bool>("requestedViewOnly");
        QTest::addColumn<bool>("forcedViewOnly");
        QTest::addColumn<bool>("badPin");
        QTest::addColumn<bool>("stalePin");
        QTest::newRow("full") << false << false << false << false;
        QTest::newRow("view") << true << false << false << false;
        QTest::newRow("forced-view") << false << true << false << false;
        QTest::newRow("bad-server-pin") << false << false << true << false;
        QTest::newRow("rotate-server-pin") << false << false << false << true;
    }
    void desktopClient() {
        QFETCH(bool, requestedViewOnly);
        QFETCH(bool, forcedViewOnly);
        QFETCH(bool, badPin);
        QFETCH(bool, stalePin);
        const bool readOnly = requestedViewOnly || forcedViewOnly;
        QVERIFY(!identityPath().isEmpty());
        QVERIFY(saveIdentity(clientIdentity.sslCertificate(), clientIdentity.sslPrivateKey()));
        const auto device = clientIdentity.sslCertificate().digest(QCryptographicHash::Sha256);
        TcpServer server;
        Peer peer(nullptr);
        ConnectionManager client;
        server.setIdentity(serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey());
        QVERIFY(server.startServer(0, QHostAddress::LocalHost));
        const auto host = QStringLiteral("127.0.0.1");
        QFile pin(pinFile(host, server.serverPort()));
        QVERIFY(pin.open(QIODevice::WriteOnly));
        const auto expectedPin = server.sslCertificate().digest(QCryptographicHash::Sha256);
        const auto savedPin = badPin ? device.first(31) : (stalePin ? device : expectedPin);
        QCOMPARE(pin.write(savedPin), savedPin.size());
        pin.close();
        bool received = false, granted = false, failed = false;
        int clipboardEvents = 0;
        int readyReports = 0;
        int nativeReports = 0;
        int clipboardPackets = 0;
        int unexpectedRequests = 0;
        peer.onClipboard = [&](quint64 id, const QByteArray& packet) {
            QVERIFY(id != 0);
            MessageHeader header{};
            QByteArray payload;
            QCOMPARE(Protocol::parseMessage(packet, header, payload), packet.size());
            if (header.type == MessageType::CLIPBOARD_SUBSCRIBE) {
                QCOMPARE(payload, QByteArray(1, static_cast<char>(peer.subscription() != 0)));
                ++clipboardEvents;
            } else {
                QCOMPARE(header.type, MessageType::CLIPBOARD_DATA);
                QCOMPARE(id, peer.subscription());
                peer.notify(header.type, payload);
            }
        };
        peer.onAuthorized = [&] {
            granted = peer.nativeSignIn();
            peer.report(DesktopState::CaptureStarting);
        };
        connect(&server, &TcpServer::newClientConnection, &peer, [&](qintptr fd) {
            QVERIFY(peer.start(fd, server.sslCertificate(), server.sslPrivateKey(),
                [forcedViewOnly](AccessSettings& out) {
                    out.port = 5921;
                    out.mode = Mode::AccessCode;
                    out.viewOnly = forcedViewOnly;
                    copyField(out.appSecret.password, L"abcdefgh2345");
                    return true;
                }));
        });
        connect(&client, &ConnectionManager::messageReceived, &peer,
                [&](MessageType type, const QByteArray& payload) {
            if (type == MessageType::CLIPBOARD_DATA) ++clipboardPackets;
            if (type == MessageType::FILE_TRANSFER_INIT) ++unexpectedRequests;
            if (type != MessageType::DESKTOP_STATE) return;
            QCOMPARE(payload.size(), 2);
            if (payload.at(0) == static_cast<char>(DesktopState::Ready)) {
                ++readyReports;
                return;
            }
            if (payload.at(0) == static_cast<char>(DesktopState::NativeSignIn)) {
                ++nativeReports;
                return;
            }
            QCOMPARE(payload.at(0), static_cast<char>(DesktopState::CaptureStarting));
            QCOMPARE(payload.at(1), static_cast<char>(readOnly));
            received = true;
        });
        connect(&client, &ConnectionManager::errorOccurred, &peer, [&] { failed = true; });
        client.setAutoReconnect(false);
        client.setAccessCode(QStringLiteral("abcdefgh2345"));
        client.setViewOnly(requestedViewOnly);
        client.connectToHost(host, server.serverPort());
        QTRY_VERIFY_WITH_TIMEOUT(received || failed, 5000);
        QCOMPARE(received, !badPin);
        QCOMPARE(granted, !badPin);
        QCOMPARE(client.isAuthenticated(), !badPin);
        QVERIFY(pin.open(QIODevice::ReadOnly));
        QCOMPARE(pin.readAll(), badPin ? savedPin : expectedPin);
        pin.close();
        if (!badPin) QVERIFY(client.isUnattended());
        QCOMPARE(peer.access.mayControl(), !badPin && !readOnly);
        if (!badPin) {
            const ClipboardMessage text(QStringLiteral("test clipboard"));
            client.setClipboardEnabled(true);
            client.sendMessage(MessageType::CLIPBOARD_DATA, text);
            client.setClipboardEnabled(false);
            peer.report(DesktopState::Ready);
            QTRY_COMPARE_WITH_TIMEOUT(readyReports, 1, 2000);
            QCOMPARE(clipboardEvents, 0);
            QCOMPARE(clipboardPackets, 0);
            peer.notify(MessageType::CLIPBOARD_DATA, text.encode());
            peer.report(DesktopState::CaptureStarting);
            peer.report(DesktopState::Ready);
            QTRY_COMPARE_WITH_TIMEOUT(readyReports, 2, 2000);
            QCOMPARE(clipboardPackets, 0);
            client.setClipboardEnabled(true);
            if (readOnly) {
                client.sendMessage(MessageType::CLIPBOARD_DATA, text);
                peer.notify(MessageType::CLIPBOARD_DATA, text.encode());
                peer.report(DesktopState::CaptureStarting);
                peer.report(DesktopState::Ready);
                QTRY_COMPARE_WITH_TIMEOUT(readyReports, 3, 2000);
                QCOMPARE(clipboardEvents, 0);
                QCOMPARE(clipboardPackets, 0);
            } else {
                QTRY_COMPARE_WITH_TIMEOUT(clipboardEvents, 1, 2000);
                const auto original = peer.subscription();
                QVERIFY(original != 0);
                peer.notify(MessageType::FILE_TRANSFER_INIT, FileTransferInit{}.encode());
                client.sendMessage(MessageType::CLIPBOARD_DATA, text);
                QTRY_COMPARE_WITH_TIMEOUT(clipboardPackets, 1, 2000);
                QCOMPARE(unexpectedRequests, 0);
                client.setClipboardEnabled(false);
                QTRY_COMPARE_WITH_TIMEOUT(clipboardEvents, 2, 2000);
                QCOMPARE(peer.subscription(), 0);
                client.setClipboardEnabled(true);
                QTRY_COMPARE_WITH_TIMEOUT(clipboardEvents, 3, 2000);
                QVERIFY(peer.subscription() != original);
                peer.report(DesktopState::CaptureStarting);
                peer.notify(MessageType::CLIPBOARD_DATA, text.encode());
                peer.report(DesktopState::Ready);
                QTRY_COMPARE_WITH_TIMEOUT(clipboardEvents, 5, 2000);
                QCOMPARE(clipboardPackets, 1);
            }

            // 单独验证客户端主动拦截，避免仅因 Peer 丢包而误判为通过。
            QVERIFY(client.consolePreview());
            const auto previous = peer.subscription();
            const int readyBefore = readyReports;
            const int packetsBefore = clipboardPackets;
            peer.report(DesktopState::NativeSignIn);
            QCOMPARE(peer.subscription(), 0);
            QTRY_COMPARE_WITH_TIMEOUT(nativeReports, 1, 2000);
            struct EncodeProbe : BaseMessage {
                mutable int calls = 0;
                QByteArray encode() const override { ++calls; return {}; }
            } probe;
            for (auto type : {MessageType::KEYBOARD_EVENT, MessageType::MOUSE_EVENT,
                              MessageType::CLIPBOARD_DATA, MessageType::FILE_TRANSFER_INIT})
                client.sendMessage(type, probe);
            QCOMPARE(probe.calls, 0);
            peer.notify(MessageType::CLIPBOARD_DATA, text.encode());
            peer.report(DesktopState::Ready);
            QTRY_COMPARE_WITH_TIMEOUT(readyReports, readyBefore + 1, 2000);
            QCOMPARE(clipboardPackets, packetsBefore);
            if (readOnly) {
                QCOMPARE(clipboardEvents, 0);
                QCOMPARE(peer.subscription(), 0);
            } else {
                QTRY_COMPARE_WITH_TIMEOUT(clipboardEvents, 7, 2000);
                QVERIFY(peer.subscription() && peer.subscription() != previous);
            }
        }
        client.disconnectFromHost();
        peer.abort();
        server.stopServer(true);
    }

    void separateControllers() {
        // 不安装服务。以两个隔离的本地身份目录模拟不同控制端，使用真实 TLS + RDCP。
        const auto profile = [](const QString& value) { qApp->setProperty("testProfile", value); };
        const auto reset = qScopeGuard([profile] { profile({}); });
        LoginThrottle throttle;
        TcpServer server;
        server.setIdentity(serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey());
        QVERIFY(server.startServer(0, QHostAddress::LocalHost));
        const auto host = QStringLiteral("127.0.0.1");
        const auto port = server.serverPort();
        const auto expected = server.sslCertificate().digest(QCryptographicHash::Sha256);
        const auto code = QStringLiteral("abcdefgh2345");
        int accepted = 0;
        connect(&server, &TcpServer::newClientConnection, &server, [&](qintptr fd) {
            auto* peer = new Peer(&server, &throttle);
            peer->onAuthorized = [&, peer] {
                QVERIFY(peer->peerCertificate().isNull());
                QVERIFY(peer->nativeSignIn());
                ++accepted;
            };
            connect(peer, &QSslSocket::disconnected, peer, &QObject::deleteLater);
            QVERIFY(peer->start(fd, server.sslCertificate(), server.sslPrivateKey(),
                [](AccessSettings& out) {
                    out.port = 5921;
                    out.mode = Mode::AccessCode;
                    copyField(out.appSecret.password, L"abcdefgh2345");
                    return true;
                }));
        });
        ConnectionManager first, second;
        first.setAutoReconnect(false);
        second.setAutoReconnect(false);
        profile("first");
        QVERIFY(!identityPath().isEmpty());
        QVERIFY(serverPin(host, port).isEmpty());
        first.setAccessCode(code);
        first.connectToHost(host, port);
        QTRY_VERIFY_WITH_TIMEOUT(first.isAuthenticated(), 5000);
        QVERIFY(first.isUnattended());
        QCOMPARE(serverPin(host, port), expected);
        const auto firstPin = pinFile(host, port);
        profile("second");
        QVERIFY(!identityPath().isEmpty());
        QVERIFY(firstPin != pinFile(host, port));
        QVERIFY(serverPin(host, port).isEmpty());
        bool rejected = false;
        connect(&second, &ConnectionManager::authenticationFailed, &second, [&](AuthResult reason) {
            rejected = reason == AuthResult::INVALID_CREDENTIALS;
        });
        second.setAccessCode(QStringLiteral("abcdefgh2346"));
        second.connectToHost(host, port);
        QTRY_VERIFY_WITH_TIMEOUT(rejected && !second.isConnected(), 5000);
        QVERIFY(!second.isAuthenticated());
        QVERIFY(serverPin(host, port).isEmpty());
        QVERIFY(first.isAuthenticated());
        second.setAccessCode(code);
        second.connectToHost(host, port);
        QTRY_VERIFY_WITH_TIMEOUT(second.isAuthenticated(), 5000);
        QVERIFY(second.isUnattended());
        QCOMPARE(serverPin(host, port), expected);
        QVERIFY(first.isAuthenticated());
        QCOMPARE(accepted, 2);
        profile("first");
        QCOMPARE(serverPin(host, port), expected);
        first.disconnectFromHost();
        QTRY_VERIFY_WITH_TIMEOUT(!first.isConnected(), 5000);
        first.connectToHost(host, port);
        QTRY_VERIFY_WITH_TIMEOUT(first.isAuthenticated(), 5000);
        QCOMPARE(accepted, 3);
        QVERIFY(second.isAuthenticated());
        first.disconnectFromHost();
        second.disconnectFromHost();
        server.stopServer(true);
    }

    void accessTls_data() {
        QTest::addColumn<bool>("viewOnly");
        QTest::addColumn<bool>("restricted");
        QTest::addColumn<QString>("scenario");
        QTest::newRow("control") << false << false << QStringLiteral("ok");
        QTest::newRow("view") << true << false << QStringLiteral("ok");
        QTest::newRow("forced-view") << false << true << QStringLiteral("ok");
        for (const auto* scenario : {"wrong-code", "wrong-digest", "reflection", "pending",
                                     "claim-self", "old-version", "auto-reconnect", "legacy-hello",
                                     "truncated-hello", "wrong-protocol", "missing-desktop",
                                     "other-release", "no-preview", "old-login", "require-old-login", "mixed",
                                     "cancel-before-auth", "no-sharing"})
            QTest::newRow(scenario) << false << false << QString::fromLatin1(scenario);
    }

    void accessTls() {
        QFETCH(bool, viewOnly);
        QFETCH(bool, restricted);
        QFETCH(QString, scenario);
        const bool pending = scenario == "pending";
        const bool claimSelf = scenario == "claim-self";
        const bool oldLogin = scenario == "old-login" || scenario == "require-old-login";
        const bool noPreview = scenario == "no-preview" || oldLogin;
        constexpr auto retired = Rdcp::WindowsLogin | Rdcp::NativeSignIn | Rdcp::RdpRecovery;
        const bool cancelBeforeAuth = scenario == "cancel-before-auth";
        const bool noSharing = scenario == "no-sharing";
        Rdcp::Status expectedStatus = Rdcp::Status::Ok;
        if (scenario == "old-version") expectedStatus = Rdcp::Status::UnsafeVersion;
        if (scenario == "legacy-hello" || scenario == "truncated-hello") expectedStatus = Rdcp::Status::Malformed;
        if (scenario == "wrong-protocol") expectedStatus = Rdcp::Status::Incompatible;
        if (scenario == "missing-desktop" || scenario == "require-old-login")
            expectedStatus = Rdcp::Status::MissingCapability;
        const bool incompatible = expectedStatus != Rdcp::Status::Ok;
        const bool initiated = scenario != "auto-reconnect";
        const bool preview = initiated && !noPreview;
        const bool wrong = scenario == "wrong-code" || scenario == "wrong-digest" || scenario == "reflection";
        AccessSettings record;
        record.port = 5921;
        record.viewOnly = restricted;
        record.mode = pending ? Mode::Pending : Mode::AccessCode;
        if (!pending) copyField(record.appSecret.password, L"abcdefgh2345");
        TcpServer server;
        Peer peer(nullptr);
        bool accepted = false, response = false, completed = false, version = false;
        QByteArray expectedProof;
        int inputs = 0;
        qint64 sent = 0, received = 0;
        // 在 Peer::start 绑定读事件之前记录输入字节数。等整批数据处理完再发 Ready，
        // 防止网络分包把预览时的输入误算为桌面输入。
        connect(&peer, &QSslSocket::readyRead, &peer, [&] {
            if (accepted) received += peer.bytesAvailable();
        });
        const QByteArray obsoleteToken(32, 'x');
        QByteArray incomplete;
        constexpr MessageType oldMessages[] = {MessageType::LOGIN_CHALLENGE, MessageType::LOGIN_ENVELOPE,
            MessageType::LOGIN_RESULT, MessageType::LOGIN_CANCEL, MessageType::LOGIN_REQUEST};
        const QByteArray frame("test-only sign-in frame");
        bool gotFrame = false, previewReported = false;
        QVERIFY(!peer.nativeSignIn());
        peer.onAuthorized = [&] {
            QCOMPARE(peer.access.mayPreview(), initiated);
            QCOMPARE(peer.nativeSignIn(), preview);
            QCOMPARE(peer.access.mayControl(), !viewOnly && !restricted);
            accepted = true;
            // 即使对方声明兼容旧版登录，也不能发送旧挑战或凭据消息。
            for (auto type : oldMessages) peer.notify(type, obsoleteToken);
            if (noSharing) peer.notify(MessageType::CLIPBOARD_DATA, ClipboardMessage(QStringLiteral("test")).encode());
            BaseMessage image;
            image.data = frame;
            QCOMPARE(peer.presentSignIn(Protocol::createMessage(MessageType::SCREEN_DATA, image)), preview);
            if (!preview) peer.report(DesktopState::Ready);
        };
        peer.onClipboard = [](quint64, const QByteArray&) { QFAIL("Unexpected clipboard subscription"); };
        peer.onInput = [&](const QByteArray&) { ++inputs; };
        connect(&server, &TcpServer::newClientConnection, &peer, [&](qintptr fd) {
            QVERIFY(peer.start(fd, serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey(),
                [&](AccessSettings& out) { out = record; return true; }));
        });
        server.setIdentity(serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey());
        QVERIFY(server.startServer(0, QHostAddress::LocalHost));
        QSslSocket client;
        auto tls = client.sslConfiguration();
        tls.addCaCertificate(server.sslCertificate());
        tls.setPeerVerifyMode(QSslSocket::VerifyPeer);
        client.setSslConfiguration(tls);
        connect(&client, &QSslSocket::encrypted, &client, [&] {
            if (scenario == "legacy-hello") {
                // 4.x 实际格式：应用版本、两个空字符串和两个意图字节，不含 RDCP 协商字段。
                BaseMessage legacy;
                legacy.data = QByteArray::fromHex("05000000 342e302e30 00000000 00000000 00 01");
                client.write(Protocol::createMessage(MessageType::VERSION_EXCHANGE, legacy));
                return;
            }
            VersionExchange hello;
            if (claimSelf) hello.clientName = QString::fromLatin1(ProtocolConstants::SelfClientName);
            hello.appVersion = QCoreApplication::applicationVersion();
            if (scenario == "old-version") hello.appVersion = QStringLiteral("4.0.0");
            if (scenario == "other-release") hello.appVersion = QStringLiteral("5.2.3");
            if (scenario == "wrong-protocol") ++hello.rdcp.version;
            if (scenario == "missing-desktop") hello.rdcp.supported &= ~Rdcp::DesktopState;
            if (noPreview) hello.rdcp.supported &= ~Rdcp::ConsolePreview;
            if (oldLogin || scenario == "mixed") hello.rdcp.supported |= retired;
            if (scenario == "require-old-login") hello.rdcp.required |= Rdcp::WindowsLogin;
            if (noSharing) hello.rdcp.supported &= ~Rdcp::Clipboard;
            hello.userInitiated = initiated;
            hello.viewOnly = viewOnly;
            BaseMessage request;
            request.data = hello.encode();
            if (scenario == "truncated-hello") request.data.chop(1);
            client.write(Protocol::createMessage(MessageType::VERSION_EXCHANGE, request));
        });
        QByteArray wire;
        connect(&client, &QSslSocket::readyRead, &client, [&] {
            wire.append(client.readAll());
            while (!wire.isEmpty()) {
                MessageHeader header;
                QByteArray payload;
                auto length = Protocol::parseMessage(wire, header, payload);
                if (length < 0) return;
                QVERIFY(length > 0);
                wire.remove(0, length);
                if (header.type == MessageType::VERSION_EXCHANGE_RESPONSE) {
                    VersionExchangeResponse hello;
                    QVERIFY(hello.decode(payload));
                    QCOMPARE(hello.appVersion, QCoreApplication::applicationVersion());
                    QVERIFY(hello.unattended);
                    QCOMPARE(hello.rdcp.version, Rdcp::Version);
                    QVERIFY(hello.rdcp.required & Rdcp::DesktopState);
                    QVERIFY(hello.rdcp.supported & Rdcp::ConsolePreview);
                    QVERIFY(!(hello.rdcp.supported & retired));
                    QCOMPARE(hello.status, expectedStatus);
                    version = true;
                    if (incompatible || pending) {
                        QVERIFY(hello.saltHex.isEmpty());
                        QCOMPARE(hello.iterations, 0u);
                        QCOMPARE(hello.keyLength, 0u);
                        continue;
                    }
                    QCOMPARE(hello.iterations, quint32(AccessProof::Iterations));
                    QCOMPARE(hello.keyLength, quint32(AccessProof::Bytes));
                    if (cancelBeforeAuth) {
                        BaseMessage cancel;
                        cancel.data = obsoleteToken;
                        client.write(Protocol::createMessage(MessageType::LOGIN_CANCEL, cancel));
                        continue;
                    }
                    const auto salt = QByteArray::fromHex(hello.saltHex.toLatin1());
                    QCOMPARE(salt.size(), AccessProof::Bytes);
                    const auto key = QPasswordDigestor::deriveKeyPbkdf2(QCryptographicHash::Sha256,
                        scenario == "wrong-code" ? "abcdefgh2346" : "abcdefgh2345", salt,
                        AccessProof::Iterations, AccessProof::Bytes);
                    auto digest = client.peerCertificate().digest(QCryptographicHash::Sha256);
                    if (scenario == "wrong-digest") digest[0] ^= 1;
                    expectedProof = AccessProof::server(key, digest);
                    const auto proof = scenario == "reflection" ? expectedProof : AccessProof::client(key, digest);
                    AuthenticationRequest auth;
                    auth.passwordHash = QString::fromLatin1(proof.toHex());
                    client.write(Protocol::createMessage(MessageType::AUTHENTICATION_REQUEST, auth));
                } else if (header.type == MessageType::AUTHENTICATION_RESPONSE) {
                    AuthenticationResponse result;
                    QVERIFY(result.decode(payload));
                    QVERIFY(version && !incompatible);
                    const auto expected = pending ? AuthResult::ACCESS_DENIED
                        : wrong ? AuthResult::INVALID_CREDENTIALS : AuthResult::SUCCESS;
                    QCOMPARE(result.result, expected);
                    QCOMPARE(result.serverProof, pending || wrong ? QByteArray{} : expectedProof);
                    response = true;
                } else if (header.type == MessageType::SCREEN_DATA) {
                    QVERIFY(response && preview && !gotFrame);
                    QCOMPARE(payload, frame);
                    gotFrame = true;
                } else if (header.type == MessageType::DESKTOP_STATE) {
                    QCOMPARE(payload.size(), 2);
                    QCOMPARE(payload[1] != 0, viewOnly || restricted);
                    MouseEvent move;
                    move.eventType = MouseEventType::MOVE;
                    move.x = move.y = move.wheelDelta = 0;
                    // 旧版消息在预览和普通桌面都必须被丢弃，不能触发回复或切换权限。
                    BaseMessage obsolete;
                    obsolete.data = obsoleteToken;
                    QByteArray batch;
                    for (auto type : oldMessages) batch += Protocol::createMessage(type, obsolete);
                    batch += Protocol::createMessage(MessageType::MOUSE_EVENT, move);
                    BaseMessage subscribe;
                    subscribe.data = QByteArray(1, char(1));
                    if (payload.at(0) == static_cast<char>(DesktopState::NativeSignIn)) {
                        QVERIFY(preview && gotFrame && !previewReported);
                        // 即便本次连接允许控制普通桌面，在登录画面也不能转发输入、订阅或传输。
                        KeyboardEvent key{};
                        key.eventType = KeyboardEventType::KEY_PRESS;
                        key.keyCode = Qt::Key_Escape;
                        batch += Protocol::createMessage(MessageType::KEYBOARD_EVENT, key);
                        batch += Protocol::createMessage(MessageType::CLIPBOARD_SUBSCRIBE, subscribe);
                        batch += Protocol::createMessage(MessageType::CLIPBOARD_DATA,
                                                         ClipboardMessage(QStringLiteral("test")));
                        batch += Protocol::createMessage(MessageType::FILE_TRANSFER_INIT, FileTransferInit{});
                        // 预览期间开始的输入包即使在 Ready 后才收齐，也不得发往新桌面。
                        const auto split = Protocol::createMessage(MessageType::MOUSE_EVENT, move);
                        batch += split.left(8);
                        incomplete = split.mid(8);
                        previewReported = true;
                    } else {
                        QCOMPARE(payload.at(0), static_cast<char>(DesktopState::Ready));
                        QCOMPARE(previewReported, preview);
                        batch.prepend(incomplete);
                        if (noSharing || viewOnly || restricted)
                            batch += Protocol::createMessage(MessageType::CLIPBOARD_SUBSCRIBE, subscribe);
                        completed = true;
                    }
                    QCOMPARE(client.write(batch), batch.size());
                    sent += batch.size();
                } else {
                    QFAIL("Unexpected message from unattended service");
                }
            }
        });
        client.connectToHostEncrypted("127.0.0.1", server.serverPort());
        if (claimSelf || incompatible || cancelBeforeAuth) {
            QTRY_VERIFY_WITH_TIMEOUT(client.state() == QAbstractSocket::UnconnectedState, 5000);
            QVERIFY(!accepted && !response);
            QCOMPARE(version, incompatible || cancelBeforeAuth);
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(response, 5000);
            QCOMPARE(accepted, !wrong && !pending);
            if (accepted) {
                if (preview) {
                    QTRY_VERIFY_WITH_TIMEOUT(previewReported && received == sent, 3000);
                    QCOMPARE(inputs, 0);
                    QCOMPARE(peer.subscription(), 0);
                    QVERIFY(!completed);
                    peer.report(DesktopState::Ready);
                }
                QTRY_VERIFY_WITH_TIMEOUT(completed && received == sent, 5000);
                const Target desktop{3, L"test", Console::Unlocked, 123};
                LocalFrontend frontend;
                QVERIFY(!peer.desktopAllowed(frontend, desktop, false));
                QVERIFY(peer.desktopAllowed(frontend, desktop, true));
                QVERIFY(!peer.desktopAllowed(frontend, {3, L"test", Console::Locked, 123}, true));
                QVERIFY(!peer.desktopAllowed(frontend, {3, L"test", Console::Unlocked, 0}, true));
                QCOMPARE(inputs, viewOnly || restricted ? 0 : 1);
                QCOMPARE(peer.subscription(), 0);
            }
        }
        QCOMPARE(gotFrame, accepted && preview);
        client.abort();
        peer.abort();
        QVERIFY(!peer.nativeSignIn());
        server.stopServer(true);
    }
};

QTEST_GUILESS_MAIN(UnattendedTest)
#include "test_unattended.moc"
