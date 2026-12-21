#include <windows.h>

#include <QtCore/QByteArray>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QStandardPaths>

#include "app/TerminalCommand.h"
#include "app/WindowsServiceInfo.h"
#include "unattended/windows/ServiceStatus.h"

// 链接时替代 SCM 和本地管道。测试进程不具备生产查询实现，场景只取自临时目录。
namespace WindowsServiceInfo {
namespace {
QByteArray scenario() {
    QFile file("service.test");
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}
}

Snapshot inspect() {
    const auto name = scenario();
    if (name == "missing") return {Installation::Missing};
    if (name == "denied") return {Installation::Denied};
    if (name == "unavailable") return {};
    Snapshot info{Installation::Installed, SERVICE_RUNNING, 42, FileState::Available, "5.1.2"};
    if (name == "match") info.fileVersion = QStringLiteral("5.1.2.304");
    if (name == "stopped") info.state = SERVICE_STOPPED;
    if (name == "paused") info.state = SERVICE_PAUSED;
    if (name == "starting") info.state = SERVICE_START_PENDING;
    if (name == "no-pid") info.pid = 0;
    if (name == "old") info.fileState = FileState::NoVersion;
    if (name == "file-denied") info.fileState = FileState::Denied;
    return info;
}

Response queryStatus(DWORD pid, Unattended::Reply& reply) {
    using namespace Unattended::ServiceStatus;
    if (pid != 42) return Response::Denied;
    const auto name = scenario();
    if (name == "identity") return Response::MissingIdentity;
    if (name == "pipe-denied") return Response::Denied;
    if (name == "timeout") return Response::Unavailable;
    if (name == "old" || name == "health") return Response::Received;
    Sync sync = Sync::Match;
    if (name == "different" || name == "corrupt" || name == "disabled") sync = Sync::Different;
    if (name == "forbidden") sync = Sync::Denied;
    if (name == "busy") sync = Sync::Busy;
    if (name == "not-configured") sync = Sync::NotConfigured;
    if (name == "no-record") sync = Sync::MissingRecord;
    if (name == "bad-record") sync = Sync::InvalidRecord;
    const auto port = sync == Sync::Denied || sync == Sync::Busy || sync == Sync::NotConfigured
        || name == "not-listening" ? 0 : 6157;
    reply = describe(QStringLiteral("5.0.1"), sync, static_cast<quint16>(port));
    if (name == "malformed") reply.nonce ^= 1ULL << 42;
    return Response::Received;
}

Response queryHealth(DWORD pid, Unattended::Reply& reply) {
    const auto name = scenario();
    if (pid != 42 || name == "timeout") return Response::Unavailable;
    if (name != "old") reply = Unattended::ServiceHealth::describe(QStringLiteral("4.3.2"), 0, 0);
    return Response::Received;
}
} // namespace WindowsServiceInfo

int main(int argc, char* argv[])
{
    QStandardPaths::setTestModeEnabled(true);
    const QDir root = QDir::current();
    if (!root.exists("cli-test.marker")) return 98;
#ifndef QT_DEBUG
    // 用隐藏控制台和测试事件验证图形启动分支。替身绝不进入真实主窗口或访问服务。
    if (argc == 3 && QByteArray(argv[1]) == "--connect"
        && QByteArray(argv[2]).startsWith("Local\\UltraDesktop GUI test ")) {
        DWORD attached[2]{};
        const bool shared = GetConsoleProcessList(attached, 2) > 1;
        if (TerminalCommand::launchDetachedGui()) return shared ? 0 : 97;
        if (shared || GetConsoleProcessList(attached, 2)) return 97;
        // 先释放工作目录，避免测试收到信号后清理临时目录时与子进程退出竞争。
        if (!QDir::setCurrent(QDir::tempPath())) return 97;
        const auto event = OpenEventA(EVENT_MODIFY_STATE, FALSE, argv[2]);
        if (!event) return 97;
        const bool signaled = SetEvent(event);
        CloseHandle(event);
        return signaled ? 0 : 97;
    }
#endif
    if (!TerminalCommand::requested(argc, argv)) return 98;
    return TerminalCommand::run(argc, argv, root.filePath("fixture.json"), root.filePath("fixture.bin"));
}
