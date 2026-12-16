#pragma once

#include <QtCore/QString>

#ifdef Q_OS_WIN
namespace TerminalCommand {
[[nodiscard]] int serviceStatus(const QString& configPath, QString& output);
}
#endif
