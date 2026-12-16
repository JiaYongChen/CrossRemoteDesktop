#pragma once

#include <QtCore/QCommandLineParser>
#include <QtCore/QString>

namespace TerminalCommand {

[[nodiscard]] bool requested(int argc, char* argv[]);
void addOptions(QCommandLineParser& parser);
// 测试替身传入隔离存储。正式入口不接受任何路径选项或环境变量覆盖。
[[nodiscard]] int run(int argc, char* argv[], const QString& configPath = {}, const QString& codePath = {});

} // namespace TerminalCommand
