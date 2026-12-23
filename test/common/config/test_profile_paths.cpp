#include <string>

#include <QtCore/QByteArray>
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QScopeGuard>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QTemporaryDir>

#if defined(Q_OS_WIN) && !defined(UD_MODE_PORTABLE)
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#endif

#include "common/config/AppPaths.h"
#if defined(Q_OS_WIN) && !defined(UD_MODE_PORTABLE)

namespace {
std::wstring native(const QString& path)
{
    return QDir::toNativeSeparators(path).toStdWString();
}

// Specify the owner even for elevated test runs. Children receive the parent's
// inheritable DACL unless the test supplies an explicit one.
bool createItem(const QString& path, const QString& sddl, const QByteArray& bytes = {})
{
    PSECURITY_DESCRIPTOR descriptor{};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.toStdWString().c_str(), SDDL_REVISION_1, &descriptor, nullptr)) return false;
    const auto release = qScopeGuard([descriptor] { LocalFree(descriptor); });
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
    if (bytes.isNull()) return CreateDirectoryW(native(path).c_str(), &sa) != FALSE;
    const auto file = CreateFileW(native(path).c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const auto close = qScopeGuard([file] { CloseHandle(file); });
    DWORD written{};
    const auto size = static_cast<DWORD>(bytes.size());
    return WriteFile(file, bytes.constData(), size, &written, nullptr) && written == size;
}

QString permissions(const QString& path)
{
    constexpr auto fields = OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    PSECURITY_DESCRIPTOR descriptor{};
    if (GetNamedSecurityInfoW(native(path).data(), SE_FILE_OBJECT, fields,
            nullptr, nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS) return {};
    const auto release = qScopeGuard([descriptor] { LocalFree(descriptor); });
    LPWSTR text{};
    if (!ConvertSecurityDescriptorToStringSecurityDescriptorW(
            descriptor, SDDL_REVISION_1, fields, &text, nullptr)) return {};
    const auto freeText = qScopeGuard([text] { LocalFree(text); });
    return QString::fromWCharArray(text);
}

int testExistingProfile(const QTemporaryDir& sandbox)
{
    // Synthetic SID to exercise additional grants without giving a real
    // user read or write access to any test files.
    const auto outsider = QStringLiteral("S-1-5-21-0-0-0-19999");
    const auto sid = AppPaths::currentSid();
    const auto owner = QStringLiteral("O:") + sid;
    const auto grants = owner + QStringLiteral("D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;%1)"
                                                "(A;OICI;0x1301ff;;;%2)").arg(sid, outsider);
    const auto parent = sandbox.filePath("Local");
    const auto root = parent + "/UltraDesktop";
    if (sid.isEmpty() || !createItem(parent, grants) || !createItem(root, owner)) return 10;
    struct Record { QString path; QByteArray data; };
    const Record files[]{
        {root + "/identity.bin", "synthetic identity"},
        {root + "/access-code.bin", "synthetic code"},
        {root + "/" + QString(64, 'a') + ".pin", QByteArray(32, 'p')}
    };
    for (const auto& record : files) {
        if (!createItem(record.path, owner, record.data)) return 11;
    }
    const auto snapshot = [&] {
        QStringList values{permissions(parent), permissions(root)};
        for (const auto& record : files) values << permissions(record.path);
        return values;
    };
    const auto original = snapshot();
    for (const auto& entry : original) {
        if (!entry.contains(outsider)) return 12;
    }
    for (const bool create : {false, true}) {
        if (!AppPaths::profileDirectory(root, create) || snapshot() != original) return 13;
    }
    for (const auto& [path, data] : files) {
        QFile file(path);
        if (AppPaths::profileKind(path) != AppPaths::ProfileKind::File
            || !file.open(QIODevice::ReadOnly) || file.readAll() != data) return 14;
    }
    // An explicit ACE, a deny for another principal and an unconventional
    // DACL are all valid when the current user can actually use the profile.
    const auto explicitRoot = parent + "/Explicit";
    if (!createItem(explicitRoot, owner + "D:P(D;OICI;FW;;;" + outsider + ")(A;OICI;FA;;;" + sid + ")"))
        return 15;
    const auto explicitAcl = permissions(explicitRoot);
    if (!explicitAcl.contains(outsider) || !AppPaths::profileDirectory(explicitRoot, true)
        || permissions(explicitRoot) != explicitAcl) return 16;

    // New profiles are protected at creation, with no changes to parents.
    const auto fresh = parent + "/Fresh";
    if (!AppPaths::profileDirectory(fresh, false) || QFileInfo::exists(fresh)) return 17;
    if (!AppPaths::profileDirectory(fresh, true)
        || AppPaths::profileOwner(fresh) != AppPaths::ProfileOwner::CurrentUser) return 18;
    const auto freshAcl = permissions(fresh);
    if (!freshAcl.contains("D:P") || freshAcl.contains(outsider) || snapshot() != original) return 19;

    const auto outside = parent + "/outside";
    const auto extra = root + "/config.json";
    if (!createItem(outside, owner, "fixture") || AppPaths::profileDirectory(outside, true)) return 20;
    if (!CreateHardLinkW(native(extra).c_str(), native(outside).c_str(), nullptr)
        || AppPaths::profileKind(extra) != AppPaths::ProfileKind::Unsafe || !QFile::remove(extra)) return 21;
    if (CreateSymbolicLinkW(native(extra).c_str(), native(outside).c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)
        || CreateSymbolicLinkW(native(extra).c_str(), native(outside).c_str(), 0)) {
        if (AppPaths::profileKind(extra) != AppPaths::ProfileKind::Unsafe || !QFile::remove(extra)) return 22;
    }
    return 0;
}
} // namespace
#endif

// Resolve production path strings only. Never read a user record or create a
// profile. Run from an unrelated directory, just like a launch via a shortcut.
int main(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);
    const auto before = AppPaths::dataDirectory();
    const auto initial = QDir::currentPath();
    QTemporaryDir cwd;
    if (!cwd.isValid() || !QDir::setCurrent(cwd.path())) return 1;
    const auto actual = AppPaths::dataDirectory();
    if (!QDir::setCurrent(initial) || before != actual || !QDir::isAbsolutePath(actual)) return 2;
#if defined(UD_MODE_INSTALLED)
    const auto local = AppPaths::knownFolder(FOLDERID_LocalAppData);
    if (local.isEmpty() || actual != local + "/UltraDesktop") return 3;
#elif defined(UD_MODE_PORTABLE)
    if (actual != app.applicationDirPath() + "/Data") return 4;
#else
#if defined(Q_OS_WIN)
    constexpr auto platform = "windows";
#elif defined(Q_OS_MACOS)
    constexpr auto platform = "macos";
#else
    constexpr auto platform = "linux";
#endif
    if (actual != QString::fromUtf8(EXPECTED_ROOT "/data/" EXPECTED_CONFIG "/") + platform) return 5;
#endif
    if (AppPaths::configFile() != actual + "/config.json" || AppPaths::logDirectory() != actual + "/logs"
        || AppPaths::accessCodeFile() != actual + "/access-code.bin"
        || AppPaths::identityFile() != actual + "/identity.bin") return 6;
#if defined(Q_OS_WIN) && !defined(UD_MODE_PORTABLE)
    return testExistingProfile(cwd);
#else
    return 0;
#endif
}
