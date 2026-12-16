#include "WindowsServiceInfo.h"

#ifdef Q_OS_WIN
#include <array>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>

#include <QtCore/QByteArray>
#include <QtCore/QDir>

#include "common/platform/DeviceIdentity.h"
#include "LocalProtocol.h"

#include <shlobj.h>
#include <winver.h>

namespace WindowsServiceInfo {
namespace {
using ServiceHandle = std::unique_ptr<std::remove_pointer_t<SC_HANDLE>, decltype(&CloseServiceHandle)>;

FileState fileError(DWORD error) {
    return error == ERROR_ACCESS_DENIED ? FileState::Denied : FileState::Unavailable;
}

// SCM 记录的命令行必须与安装脚本的固定绝对路径一致。不要解析参数、展开环境变量或访问任意路径。
FileState installedVersion(SC_HANDLE manager, QString& version) {
    const ServiceHandle service(OpenServiceW(manager, Unattended::ServiceName, SERVICE_QUERY_CONFIG),
                                CloseServiceHandle);
    if (!service) return fileError(GetLastError());
    alignas(QUERY_SERVICE_CONFIGW) std::array<BYTE, 8192> buffer{};
    auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer.data());
    DWORD size{};
    if (!QueryServiceConfigW(service.get(), config, sizeof(buffer), &size)) return fileError(GetLastError());
    if (!config->lpBinaryPathName) return FileState::Unavailable;

    PWSTR folder{};
    const auto result = SHGetKnownFolderPath(FOLDERID_ProgramFiles, KF_FLAG_DONT_VERIFY, nullptr, &folder);
    if (FAILED(result) || !folder) {
        CoTaskMemFree(folder);
        return result == E_ACCESSDENIED ? FileState::Denied : FileState::Unavailable;
    }
    const auto path = QString::fromWCharArray(folder) + QStringLiteral("\\UltraDesktop Unattended\\UltraDesktopService.exe");
    CoTaskMemFree(folder);
    if (QString::fromWCharArray(config->lpBinaryPathName).compare('"' + path + '"', Qt::CaseInsensitive) != 0)
        return FileState::Unavailable;
    return readVersion(path, version);
}
} // namespace

FileState readVersion(const QString& path, QString& version) {
    version.clear();
    const auto file = QDir::toNativeSeparators(path);
    if (file.size() < 4 || file.mid(1, 2) != QStringLiteral(":\\") || file.contains(QChar::Null)
        || file.indexOf(':', 2) >= 0 || GetDriveTypeW(file.left(3).toStdWString().c_str()) != DRIVE_FIXED)
        return FileState::Unavailable;

    // 每一级都先检查，避免通过目录联接、符号链接读到其他文件或网络位置。
    const auto name = file.toStdWString();
    for (auto end = name.find(L'\\', 3); ; end = name.find(L'\\', end + 1)) {
        const DWORD attributes = GetFileAttributesW(name.substr(0, end).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) return fileError(GetLastError());
        if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) return FileState::Unavailable;
        if (end == std::wstring::npos) break;
    }

    DWORD unused{};
    const DWORD size = GetFileVersionInfoSizeW(name.c_str(), &unused);
    if (!size) {
        const auto error = GetLastError();
        if (error == ERROR_RESOURCE_DATA_NOT_FOUND || error == ERROR_RESOURCE_TYPE_NOT_FOUND
            || error == ERROR_RESOURCE_NAME_NOT_FOUND || error == ERROR_RESOURCE_LANG_NOT_FOUND)
            return FileState::NoVersion;
        return fileError(error);
    }
    if (size > 1024 * 1024) return FileState::Unavailable;
    QByteArray data(size, Qt::Uninitialized);
    if (!GetFileVersionInfoW(name.c_str(), 0, size, data.data())) return fileError(GetLastError());
    void* value{};
    UINT length{};
    if (!VerQueryValueW(data.data(), L"\\", &value, &length) || !value || length < sizeof(VS_FIXEDFILEINFO))
        return FileState::Unavailable;
    const auto* info = static_cast<const VS_FIXEDFILEINFO*>(value);
    if (info->dwSignature != VS_FFI_SIGNATURE) return FileState::Unavailable;
    version = QStringLiteral("%1.%2.%3").arg(HIWORD(info->dwFileVersionMS)).arg(LOWORD(info->dwFileVersionMS))
                  .arg(HIWORD(info->dwFileVersionLS));
    if (const auto revision = LOWORD(info->dwFileVersionLS)) version += '.' + QString::number(revision);
    return FileState::Available;
}

Snapshot inspect() {
    Snapshot result;
    const ServiceHandle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT), CloseServiceHandle);
    if (!manager) {
        if (GetLastError() == ERROR_ACCESS_DENIED) result.installation = Installation::Denied;
        return result;
    }
    const ServiceHandle service(OpenServiceW(manager.get(), Unattended::ServiceName, SERVICE_QUERY_STATUS),
                                CloseServiceHandle);
    if (!service) {
        const auto error = GetLastError();
        if (error == ERROR_SERVICE_DOES_NOT_EXIST) result.installation = Installation::Missing;
        else if (error == ERROR_ACCESS_DENIED) result.installation = Installation::Denied;
        return result;
    }
    SERVICE_STATUS_PROCESS status{};
    DWORD bytes{};
    if (!QueryServiceStatusEx(service.get(), SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&status),
                              sizeof(status), &bytes)) {
        if (GetLastError() == ERROR_ACCESS_DENIED) result.installation = Installation::Denied;
        return result;
    }
    result.installation = Installation::Installed;
    result.state = status.dwCurrentState;
    result.pid = status.dwProcessId;
    // 读取文件所需的权限与查询状态分开，版本不可用时也保留已确认的状态。
    result.fileState = installedVersion(manager.get(), result.fileVersion);
    return result;
}

Response queryStatus(DWORD pid, Unattended::Reply& reply) {
    // 只加载已有设备证书，不调用初始化或绑定。服务自行读取控制台用户的加密记录。
    Unattended::Request request;
    request.command = Unattended::Command::Inspect;
    QSslCertificate certificate;
    QSslKey key;
    if (!Unattended::loadIdentity(certificate, key)) return Response::MissingIdentity;
    const auto digest = certificate.digest(QCryptographicHash::Sha256);
    if (digest.size() != sizeof(request.device)) return Response::MissingIdentity;
    std::memcpy(request.device, digest.constData(), sizeof(request.device));
    bool denied = false;
    if (pid && Unattended::exchange(request, reply, 2000, pid, &denied)) return Response::Received;
    return denied ? Response::Denied : Response::Unavailable;
}

Response queryHealth(DWORD pid, Unattended::Reply& reply) {
    Unattended::Request request;
    request.command = Unattended::Command::Health;
    bool denied = false;
    if (pid && Unattended::exchange(request, reply, 800, pid, &denied)) return Response::Received;
    return denied ? Response::Denied : Response::Unavailable;
}

} // namespace WindowsServiceInfo
#endif
