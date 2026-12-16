#include <QtCore/QDir>
#include <QtCore/QStandardPaths>

#include "app/TerminalCommand.h"

int main(int argc, char* argv[])
{
    QStandardPaths::setTestModeEnabled(true);
    const QDir root = QDir::current();
    if (!root.exists("cli-test.marker") || !TerminalCommand::requested(argc, argv)) return 98;
    return TerminalCommand::run(argc, argv, root.filePath("fixture.json"), root.filePath("fixture.bin"));
}
