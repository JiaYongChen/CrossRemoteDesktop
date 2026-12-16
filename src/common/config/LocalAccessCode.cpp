#include "LocalAccessCode.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QMessageAuthenticationCode>
#include <QtCore/QScopeGuard>
#include <QtCore/QStandardPaths>
#ifdef Q_OS_WIN
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "RemoteAccessSettings.h"
#include "SecurityConstants.h"
#include "common/crypto/PasswordCrypto.h"

namespace LocalAccessCode {
namespace {
// 只有系统明确报告文件不存在时才允许回退。QFileInfo::exists 无法区分拒绝访问。
State readExisting(const QString& path, qsizetype limit, QByteArray& bytes, State oversized = State::ReadError)
{
#ifdef Q_OS_WIN
    const auto name = QDir::toNativeSeparators(path);
    const auto file = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return State::Uninitialized;
        return error == ERROR_ACCESS_DENIED ? State::PermissionDenied : State::ReadError;
    }
    const auto close = qScopeGuard([file] { CloseHandle(file); });
    LARGE_INTEGER size{};
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileSizeEx(file, &size)
        || size.QuadPart < 0) return State::ReadError;
    if (size.QuadPart > limit) return oversized;
    bytes.resize(static_cast<qsizetype>(size.QuadPart));
    DWORD count = 0;
    if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr)
        || count != static_cast<DWORD>(bytes.size())) return State::ReadError;
#else
    const auto fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return State::Uninitialized;
        return (errno == EACCES || errno == EPERM) ? State::PermissionDenied : State::ReadError;
    }
    const auto close = qScopeGuard([fd] { ::close(fd); });
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) return State::ReadError;
    if (info.st_size > limit) return oversized;
    QFile file;
    if (!file.open(fd, QIODevice::ReadOnly)) return State::ReadError;
    bytes = file.read(limit + 1);
    if (file.error() != QFileDevice::NoError || bytes.size() != info.st_size) return State::ReadError;
#endif
    return State::Available;
}
} // namespace

QString userFile()
{
#ifdef Q_OS_WIN
    const auto base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (!base.isEmpty()) return base + QStringLiteral("/UltraDesktop/access-code.bin");
#endif
    return {};
}

QByteArray migrationProof(const QString& previous, const QString& replacement)
{
    return QMessageAuthenticationCode::hash(
        QByteArrayLiteral("UltraDesktop/access-code-migration/v1/") + replacement.toLatin1(),
        previous.toUtf8(), QCryptographicHash::Sha256);
}

Result readRecord(const QJsonObject& server, const QString& codeFile, QString* legacyCode)
{
    if (legacyCode) legacyCode->clear();
    QString ciphertext;
    QByteArray bytes;
    const auto state = codeFile.isEmpty() ? State::Uninitialized
        : readExisting(codeFile, 16384, bytes, State::DecryptionFailed);
    if (state == State::Available) {
        ciphertext = QString::fromLatin1(bytes);
    } else if (state != State::Uninitialized) {
        return {state, {}};
    } else if (server.contains("accessCode")) {
        ciphertext = server.value("accessCode").toString();
    } else {
        return {State::Uninitialized, {}};
    }
    const auto record = PasswordCrypto::unseal(Purpose, ciphertext);
    if (record.startsWith('A') || record.startsWith('P')) {
        const auto code = record.mid(1);
        if (RemoteAccessSettings::validCode(code)) return {State::Available, record};
        if (legacyCode && RemoteAccessSettings::validLegacyCode(code)) *legacyCode = code;
    }
    // M 和 R 仅用于服务确认前的过渡。旧码证明与新码一起加密，不能拼入显示或终端输出。
    constexpr int length = SecurityConstants::AccessCodeLength;
    const auto code = record.mid(1, length);
    if (RemoteAccessSettings::validCode(code)) {
        if (record.startsWith('R') && record.size() == 1 + length)
            return {State::Available, 'P' + code, {}, true};
        if (record.startsWith('M') && record.size() == 1 + length + 64) {
            const auto hex = record.mid(1 + length).toLatin1();
            const auto proof = QByteArray::fromHex(hex);
            if (proof.toHex() == hex) return {State::Available, 'P' + code, proof};
        }
    }
    return {State::DecryptionFailed, {}};
}

static State readConfig(const QString& configFile, QJsonObject& server)
{
    QByteArray bytes;
    const auto state = readExisting(configFile, 64 * 1024 * 1024, bytes);
    if (state == State::Available) {
        const auto doc = QJsonDocument::fromJson(bytes);
        const auto field = doc.object().value("Server");
        if (!doc.isObject() || (!field.isUndefined() && !field.isObject())) return State::ReadError;
        server = field.toObject();
        // 兼容旧开关，但永不在终端迁移、解密或输出旧版密码。
        const auto enabled = server.value("passwordEnabled");
        if (!enabled.isUndefined() && !enabled.isBool()) return State::ReadError;
        if (!enabled.toBool(true)) return State::Disabled;
        const auto initialized = server.value("accessCodeInitialized");
        if (!initialized.isUndefined() && !initialized.toBool()) return State::ReadError;
    } else if (state != State::Uninitialized) {
        return state;
    }
    return State::Available;
}

State checkConfig(const QString& configFile)
{
    QJsonObject server;
    return readConfig(configFile, server);
}

Result query(const QString& configFile, const QString& codeFile)
{
    QJsonObject server;
    const auto state = readConfig(configFile, server);
    if (state != State::Available) return {state, {}};
    auto result = readRecord(server, codeFile);
    if (result.state == State::Uninitialized && server.contains("accessCodeInitialized"))
        result.state = State::ReadError;
    return result;
}
} // namespace LocalAccessCode
