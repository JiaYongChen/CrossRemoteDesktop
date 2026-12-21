#include "TerminalServiceStatus.h"

#ifdef Q_OS_WIN
#include <QtCore/QCoreApplication>
#include <QtCore/QStringList>

#include "BuildVersion.h"
#include "WindowsServiceInfo.h"
#include "common/config/LocalAccessCode.h"
#include "unattended/windows/ServiceStatus.h"

namespace TerminalCommand {
namespace {
using namespace WindowsServiceInfo;
using namespace Unattended::ServiceStatus;

QString stateName(DWORD state)
{
    switch (state) {
    case SERVICE_RUNNING: return QCoreApplication::translate("TerminalCommand", "运行中");
    case SERVICE_STOPPED: return QCoreApplication::translate("TerminalCommand", "已停止");
    case SERVICE_START_PENDING: return QCoreApplication::translate("TerminalCommand", "正在启动");
    case SERVICE_STOP_PENDING: return QCoreApplication::translate("TerminalCommand", "正在停止");
    case SERVICE_PAUSED: return QCoreApplication::translate("TerminalCommand", "已暂停");
    case SERVICE_PAUSE_PENDING: return QCoreApplication::translate("TerminalCommand", "正在暂停");
    case SERVICE_CONTINUE_PENDING: return QCoreApplication::translate("TerminalCommand", "正在恢复");
    default: return QCoreApplication::translate("TerminalCommand", "状态未知");
    }
}

QString installedFile(const Snapshot& info)
{
    switch (info.fileState) {
    case FileState::Available: return info.fileVersion;
    case FileState::Denied: return QCoreApplication::translate("TerminalCommand", "权限不足");
    case FileState::NoVersion: return QCoreApplication::translate("TerminalCommand", "文件无版本信息");
    default: return QCoreApplication::translate("TerminalCommand", "无法读取或确认服务文件");
    }
}

struct RunningResult {
    Report report;
    int status = 10;
};

RunningResult running(DWORD pid, const QString& configPath)
{
    Unattended::Reply reply;
    const auto response = queryStatus(pid, reply);
    auto report = response == Response::Received ? parse(reply) : Report{};
    if (report.version.isEmpty()) {
        // 旧的 Health 指令最多证明实际运行版本，绝不能用文件版本或应用版本补齐。
        Unattended::Reply health;
        const auto fallback = queryHealth(pid, health);
        if (fallback == Response::Received) report.version = Unattended::ServiceHealth::version(health);
        return {report, response == Response::Denied || fallback == Response::Denied ? 4 : 10};
    }
    // 通过退出码保留同步核验结果。配置已关闭保护或损坏时，不能把旧码报告为有效。
    if (report.sync == Sync::Denied) return {report, 4};
    if (report.sync != Sync::Match && report.sync != Sync::Different) return {report};
    switch (LocalAccessCode::checkConfig(configPath)) {
    case LocalAccessCode::State::Available:
        return {report, report.sync == Sync::Match ? 0 : 9};
    case LocalAccessCode::State::PermissionDenied:
        return {report, 4};
    default:
        return {report};
    }
}
} // namespace

int serviceStatus(const QString& configPath, QString& output)
{
    const auto info = inspect();
    QStringList lines{
        QCoreApplication::translate("TerminalCommand", "应用发布版本：%1").arg(QString::fromLatin1(UD_RELEASE_VERSION_STR)),
        QCoreApplication::translate("TerminalCommand", "应用内部版本：%1").arg(QString::fromLatin1(UD_FULL_VERSION_STR))};
    int status = 10;
    QString installationError;
    switch (info.installation) {
    case Installation::Missing:
        installationError = QCoreApplication::translate("TerminalCommand", "未安装");
        status = 8;
        break;
    case Installation::Denied:
        installationError = QCoreApplication::translate("TerminalCommand", "权限不足，无法查询服务");
        status = 4;
        break;
    case Installation::Unavailable:
        installationError = QCoreApplication::translate("TerminalCommand", "服务管理器暂不可用");
        break;
    case Installation::Installed:
        lines << QCoreApplication::translate("TerminalCommand", "服务：已安装（%1）").arg(stateName(info.state))
              << QCoreApplication::translate("TerminalCommand", "已安装服务文件版本：%1").arg(installedFile(info));
        if (info.state == SERVICE_RUNNING && info.pid) {
            const auto [report, exitCode] = running(info.pid, configPath);
            status = exitCode;
            lines << QCoreApplication::translate("TerminalCommand", "运行中的服务技术版本：%1").arg(
                report.version.isEmpty() ? QCoreApplication::translate("TerminalCommand", "服务未提供可核验的版本信息")
                                         : report.version);
            if (report.port)
                lines << QCoreApplication::translate("TerminalCommand", "实际监听端口：%1").arg(report.port);
            else if (report.sync == Sync::Match || report.sync == Sync::Different)
                lines << QCoreApplication::translate("TerminalCommand", "实际监听端口：未监听");
        } else if (info.state == SERVICE_STOPPED || info.state == SERVICE_PAUSED) {
            status = 8;
        }
        break;
    }
    if (!installationError.isEmpty())
        lines << QCoreApplication::translate("TerminalCommand", "服务：%1").arg(installationError);
    output = lines.join(QLatin1Char('\n'));
    return status;
}
} // namespace TerminalCommand
#endif
