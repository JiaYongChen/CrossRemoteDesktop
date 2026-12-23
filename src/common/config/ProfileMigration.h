#pragma once

#include <memory>
#include <utility>
#include <vector>

#include <QtCore/QByteArray>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>
#include <QtCore/QList>
#include <QtCore/QLockFile>
#include <QtCore/QRegularExpression>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QTemporaryFile>

#ifdef Q_OS_WIN
#include <QtNetwork/QSslCertificate>
#include <QtNetwork/QSslKey>
#include <windows.h>

#include "AppPaths.h"
#include "LocalAccessCode.h"
#include "common/platform/DeviceIdentity.h"
#else
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ProfileMigration {

enum class Result { Success, Conflict, Unsafe, Failed };
enum class Step { None, Destination, Lock, Marker, Unsafe, Owner, Proof, AccessDenied, Read, Validate, Conflict, Write };

struct Issue {
    Step step = Step::None;
    QString path;
};

namespace Detail {

#ifdef Q_OS_WIN
using Kind = AppPaths::ProfileKind;

inline Kind kind(const QString& path)
{
    return AppPaths::profileKind(path);
}

#if defined(UD_MODE_DEVELOPMENT) || defined(UD_MODE_INSTALLED)
// Old installed and development builds could have run elevated. Group
// ownership alone cannot identify the Windows account that used the files.
class WindowsProfileSource
{
public:
    using OwnerLookup = AppPaths::ProfileOwner (*)(const QString&);

    explicit WindowsProfileSource(OwnerLookup lookup) : ownerOf(lookup) {}

    // Keep the source and its approved inputs fixed until publication. In
    // particular the file whose DPAPI record is checked must be the same
    // one we hashed and later copy.
    [[nodiscard]] Step pin(const QString& path, bool directory)
    {
        const auto native = QDir::toNativeSeparators(path).toStdWString();
        const auto raw = CreateFileW(native.c_str(), FILE_READ_ATTRIBUTES | FILE_READ_DATA,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (raw == INVALID_HANDLE_VALUE)
            return GetLastError() == ERROR_ACCESS_DENIED ? Step::AccessDenied : Step::Read;
        handles.emplace_back(raw);
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(raw, &info) || GetFileType(raw) != FILE_TYPE_DISK
            || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
            || bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory
            || (!directory && info.nNumberOfLinks != 1)) return Step::Unsafe;
        return Step::None;
    }

    [[nodiscard]] bool acceptOwner(const QString& path)
    {
        const auto owner = ownerOf(path);
        if (owner == AppPaths::ProfileOwner::Administrators) needsProof = true;
        return owner == AppPaths::ProfileOwner::CurrentUser || owner == AppPaths::ProfileOwner::Administrators;
    }

    // Called only after the existing format and decryption checks pass.
    void verified(const QString& name)
    {
        hasInputs = true;
        if (name == "access-code.bin" || name == "identity.bin") accountVerified = true;
    }

    [[nodiscard]] bool approved() const { return !hasInputs || !needsProof || accountVerified; }

private:
    struct Close {
        void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
    };
    std::vector<std::unique_ptr<void, Close>> handles;
    OwnerLookup ownerOf;
    bool needsProof = false;
    bool hasInputs = false;
    bool accountVerified = false;
};
#endif
#else
enum class Kind { Missing, Directory, File, Unsafe };

inline Kind kind(const QString& path)
{
    struct stat info{};
    if (::lstat(QFile::encodeName(path).constData(), &info) != 0)
        return errno == ENOENT ? Kind::Missing : Kind::Unsafe;
    if (S_ISDIR(info.st_mode)) return Kind::Directory;
    return S_ISREG(info.st_mode) && info.st_nlink == 1 ? Kind::File : Kind::Unsafe;
}
#endif

inline bool read(const QString& path, QByteArray& bytes, qint64 limit = 64 * 1024 * 1024)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    const auto size = file.size();
    if (size < 0 || size > limit) return false;
    bytes = file.read(size + 1);
    return file.error() == QFileDevice::NoError && bytes.size() == size && file.size() == size;
}

// A same-directory rename publishes a complete file without replacing an
// existing one, even if another writer won the race after preflight.
inline Result publish(const QString& path, const QByteArray& bytes)
{
    QTemporaryFile temp(path + QStringLiteral(".XXXXXX"));
    if (!temp.open() || temp.write(bytes) != bytes.size() || !temp.flush()) return Result::Failed;
    temp.close();
    if (!temp.rename(path)) return kind(path) == Kind::Missing ? Result::Failed : Result::Conflict;
    temp.setAutoRemove(false);
    return Result::Success;
}

inline Result check(const QString& name, const QDir& source, const QDir& target,
                    const QByteArray& bytes, const QByteArray* existing)
{
    if (name == "config.json") {
        const auto config = QJsonDocument::fromJson(bytes);
        const auto server = config.object().value("Server");
        if (!config.isObject() || (!server.isUndefined() && !server.isObject())) return Result::Failed;
        if (existing && config != QJsonDocument::fromJson(*existing)) return Result::Conflict;
        return Result::Success;
    }
#ifdef Q_OS_WIN
    if (name == "identity.bin") {
        QSslCertificate certificate, otherCertificate;
        QSslKey key, otherKey;
        if (!Unattended::loadIdentity(certificate, key, source.filePath(name))) return Result::Failed;
        if (existing && (!Unattended::loadIdentity(otherCertificate, otherKey, target.filePath(name))
                         || certificate != otherCertificate || key != otherKey)) return Result::Conflict;
        return Result::Success;
    }
    if (name == "access-code.bin") {
        const auto record = LocalAccessCode::readRecord({}, source.filePath(name));
        if (record.state != LocalAccessCode::State::Available) return Result::Failed;
        if (existing) {
            const auto other = LocalAccessCode::readRecord({}, target.filePath(name));
            if (other.state != record.state || other.record != record.record
                || other.migrationProof != record.migrationProof || other.recovery != record.recovery)
                return Result::Conflict;
        }
        return Result::Success;
    }
    if (name.endsWith(".pin") && bytes.size() != 32) return Result::Failed;
#else
    Q_UNUSED(source);
    Q_UNUSED(target);
#endif
    return existing && *existing != bytes ? Result::Conflict : Result::Success;
}

} // namespace Detail

// The caller selects and verifies the profile roots for this user and mode.
// Never enumerate recursively: on Unix the old root is the executable directory.
using SourceCheck = bool (*)(const QString&);
[[nodiscard]] inline Result migrate(const QString& source, const QString& destination,
                                    SourceCheck approved = nullptr, Issue* issue = nullptr
#if defined(Q_OS_WIN) && (defined(UD_MODE_DEVELOPMENT) || defined(UD_MODE_INSTALLED))
                                    , Detail::WindowsProfileSource::OwnerLookup ownerOf = AppPaths::profileOwner
#endif
                                    )
{
    using Detail::Kind;
    using Detail::kind;
    if (issue) *issue = {};
    const auto fail = [issue](Step step, const QString& path, Result result = Result::Unsafe) {
        if (issue) *issue = {step, path};
        return result;
    };
    if (!QDir::isAbsolutePath(source)) return fail(Step::Unsafe, source);
    if (!QDir::isAbsolutePath(destination) || kind(destination) != Kind::Directory)
        return fail(Step::Destination, destination);
    const QDir from(source), to(destination);
    if (from == to) return kind(source) == Kind::Directory ? Result::Success : fail(Step::Unsafe, source);
    const auto done = to.filePath(QStringLiteral("profile-migration-v2.done"));
    const auto lockPath = done + QStringLiteral(".lock");
    const auto lockKind = kind(lockPath);
    if (lockKind != Kind::Missing && lockKind != Kind::File) return fail(Step::Unsafe, lockPath);
    QLockFile lock(lockPath);
    if (!lock.tryLock(2000)) {
#ifdef Q_OS_WIN
        if (lock.error() == QLockFile::PermissionError) return fail(Step::AccessDenied, lockPath, Result::Failed);
#endif
        return fail(Step::Lock, lockPath, Result::Failed);
    }
    const auto marker = QByteArrayLiteral("2\n");
    const auto doneKind = kind(done);
    if (doneKind != Kind::Missing) {
        QByteArray previous;
        return doneKind == Kind::File && Detail::read(done, previous, marker.size()) && previous == marker
            ? Result::Success : fail(Step::Marker, done);
    }
    const auto complete = [&] {
        const auto result = Detail::publish(done, marker);
        return result == Result::Success ? result : fail(Step::Marker, done, result);
    };
    if (approved && !approved(source)) return fail(Step::Unsafe, source);
    const auto sourceKind = kind(source);
    if (sourceKind == Kind::Missing) return complete();
    if (sourceKind != Kind::Directory) return fail(Step::Unsafe, source);
#if defined(Q_OS_WIN) && (defined(UD_MODE_DEVELOPMENT) || defined(UD_MODE_INSTALLED))
    Detail::WindowsProfileSource legacy(ownerOf);
    if (!AppPaths::safeChain(source)) return fail(Step::Unsafe, source);
    if (const auto step = legacy.pin(source, true); step != Step::None) return fail(step, source);
    if (!legacy.acceptOwner(source)) return fail(Step::Owner, source);
#else
    if (!from.isReadable()) return fail(Step::Unsafe, source);
#endif

    QStringList names{QStringLiteral("config.json")};
    const QRegularExpression backup(QStringLiteral(R"(\Aconfig\.before-import-[0-9]{8}-[0-9]{6}-[a-f0-9]{10}\.json\z)"));
#ifdef Q_OS_WIN
    names << QStringLiteral("identity.bin") << QStringLiteral("access-code.bin");
    const QRegularExpression pin(QStringLiteral(R"(\A[a-f0-9]{64}\.pin\z)"));
    for (const auto& dir : {from, to}) {
        const auto logs = kind(dir.filePath("logs"));
        if (logs != Kind::Missing && logs != Kind::Directory) return fail(Step::Unsafe, dir.filePath("logs"));
#if defined(UD_MODE_DEVELOPMENT) || defined(UD_MODE_INSTALLED)
        if (dir == from && logs == Kind::Directory) {
            const auto path = dir.filePath("logs");
            if (const auto step = legacy.pin(path, true); step != Step::None) return fail(step, path);
            if (!legacy.acceptOwner(path)) return fail(Step::Owner, path);
        }
#endif
    }
    names << QStringLiteral("logs/service-update.log") << QStringLiteral("logs/service-update.log.1")
          << QStringLiteral("logs/UltraDesktop.log");
#endif
    for (const auto& name : from.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) {
        if (backup.match(name).hasMatch()) names << name;
#ifdef Q_OS_WIN
        if (pin.match(name).hasMatch()) names << name;
#endif
    }

    // Check every source and conflict before publishing anything. Keep only
    // digests in the plan, so a long import history need not fit in memory.
    struct Item { QString name; QByteArray digest; };
    QList<Item> plan;
    for (const auto& name : std::as_const(names)) {
        const auto input = from.filePath(name);
        const auto output = to.filePath(name);
        const auto inputKind = kind(input);
        if (inputKind == Kind::Missing) continue;
        const auto outputKind = kind(output);
        if (inputKind != Kind::File) return fail(Step::Unsafe, input);
        if (outputKind != Kind::Missing && outputKind != Kind::File) return fail(Step::Unsafe, output);
        // Old builds could log to the new destination already. Leave both
        // logs in place without turning an unrelated log into an identity conflict.
        if (name.startsWith("logs/") && outputKind == Kind::File) continue;
#if defined(Q_OS_WIN) && (defined(UD_MODE_DEVELOPMENT) || defined(UD_MODE_INSTALLED))
        if (const auto step = legacy.pin(input, false); step != Step::None) return fail(step, input);
        if (!legacy.acceptOwner(input)) return fail(Step::Owner, input);
#elif defined(UD_MODE_DEVELOPMENT)
        if (QFileInfo(input).ownerId() != ::geteuid()) return fail(Step::Owner, input);
#endif
        QByteArray bytes, existing;
        if (!Detail::read(input, bytes)) return fail(Step::Read, input, Result::Failed);
        if (outputKind == Kind::File && !Detail::read(output, existing))
            return fail(Step::Read, output, Result::Failed);
        const auto status = Detail::check(name, from, to, bytes, outputKind == Kind::File ? &existing : nullptr);
        if (status == Result::Conflict) return fail(Step::Conflict, output, status);
        if (status != Result::Success) return fail(Step::Validate, input, status);
#if defined(Q_OS_WIN) && (defined(UD_MODE_DEVELOPMENT) || defined(UD_MODE_INSTALLED))
        legacy.verified(name);
#endif
        if (outputKind == Kind::Missing)
            plan.append({name, QCryptographicHash::hash(bytes, QCryptographicHash::Sha256)});
    }
#if defined(Q_OS_WIN) && (defined(UD_MODE_DEVELOPMENT) || defined(UD_MODE_INSTALLED))
    if (!legacy.approved()) return fail(Step::Proof, source);
#endif

    // Interrupted copies are resumable: identical files pass the next preflight,
    // and only a fully completed migration suppresses future imports.
    for (const auto& item : std::as_const(plan)) {
        const auto input = from.filePath(item.name);
        if (kind(source) != Kind::Directory) return fail(Step::Unsafe, source);
        if (kind(destination) != Kind::Directory) return fail(Step::Destination, destination);
        if (item.name.startsWith("logs/")) {
            if (kind(from.filePath("logs")) != Kind::Directory) return fail(Step::Unsafe, from.filePath("logs"));
            if (kind(to.filePath("logs")) == Kind::Missing && !to.mkdir("logs"))
                return fail(Step::Write, to.filePath("logs"), Result::Failed);
            if (kind(to.filePath("logs")) != Kind::Directory) return fail(Step::Unsafe, to.filePath("logs"));
        }
        if (kind(input) != Kind::File) return fail(Step::Unsafe, input);
        QByteArray bytes;
        if (!Detail::read(input, bytes) || QCryptographicHash::hash(bytes, QCryptographicHash::Sha256) != item.digest)
            return fail(Step::Read, input, Result::Failed);
        const auto output = to.filePath(item.name);
        const auto status = Detail::publish(output, bytes);
        if (status == Result::Conflict) return fail(Step::Conflict, output, status);
        if (status != Result::Success) return fail(Step::Write, output, status);
    }
    return complete();
}

} // namespace ProfileMigration
