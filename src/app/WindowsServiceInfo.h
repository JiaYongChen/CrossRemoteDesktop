#pragma once

#include <QtCore/qglobal.h>

#ifdef Q_OS_WIN
#include <QtCore/QString>
#include <QtCore/qt_windows.h>
#include <winsvc.h>

namespace Unattended { struct Reply; }

namespace WindowsServiceInfo {

enum class Installation { Installed, Missing, Denied, Unavailable };
enum class FileState { Available, NoVersion, Denied, Unavailable };

struct Snapshot {
    Installation installation = Installation::Unavailable;
    DWORD state{};
    DWORD pid{};
    FileState fileState = FileState::Unavailable;
    QString fileVersion;
};

enum class Response { Received, Unavailable, MissingIdentity, Denied };

[[nodiscard]] Snapshot inspect();
[[nodiscard]] Response queryStatus(DWORD pid, Unattended::Reply& reply);
[[nodiscard]] Response queryHealth(DWORD pid, Unattended::Reply& reply);
[[nodiscard]] FileState readVersion(const QString& path, QString& version);

} // namespace WindowsServiceInfo
#endif
