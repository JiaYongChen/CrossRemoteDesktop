#include "TerminalServiceStatus.h"

#ifdef Q_OS_WIN
#include <QtCore/QCoreApplication>
#include <QtCore/QStringList>

#include "WindowsServiceInfo.h"
#include "common/config/LocalAccessCode.h"
#include "ServiceStatus.h"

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

struct Result {
    Report report;
    QString reason;
    int status = 10;
};

Result running(DWORD pid, const QString& configPath)
{
    Unattended::Reply reply;
    const auto response = queryStatus(pid, reply);
    auto report = response == Response::Received ? parse(reply) : Report{};
    if (report.version.isEmpty()) {
        // 旧的 Health 指令最多证明实际运行版本，绝不能用文件版本或应用版本补齐。
        Unattended::Reply health;
        const auto fallback = queryHealth(pid, health);
        if (fallback == Response::Received) report.version = Unattended::ServiceHealth::version(health);
        if (response == Response::Denied || fallback == Response::Denied)
            return {report, QCoreApplication::translate("TerminalCommand", "无权访问服务管道"), 4};
        if (response == Response::MissingIdentity)
            return {report, QCoreApplication::translate("TerminalCommand", "本机设备身份缺失或无法读取")};
        if (response == Response::Received)
            return {report, QCoreApplication::translate("TerminalCommand", "服务不支持只读核验或返回了无效响应")};
        return {report, QCoreApplication::translate("TerminalCommand", "服务暂不可用或服务身份核验失败")};
    }
    switch (report.sync) {
    case Sync::Busy:
        return {report, QCoreApplication::translate("TerminalCommand", "服务正在更新或用户会话发生变化")};
    case Sync::Denied:
        return {report, QCoreApplication::translate("TerminalCommand", "权限不足，请在已解锁的本机桌面使用服务认可的应用和用户账户"), 4};
    case Sync::NotConfigured:
        return {report, QCoreApplication::translate("TerminalCommand", "服务尚无有效的识别码配置")};
    case Sync::MissingRecord:
        return {report, QCoreApplication::translate("TerminalCommand", "本机识别码尚未初始化或用户记录缺失")};
    case Sync::InvalidRecord:
        return {report, QCoreApplication::translate("TerminalCommand", "无法读取或解密本机识别码记录")};
    case Sync::Match:
    case Sync::Different:
        break;
    default:
        return {report, QCoreApplication::translate("TerminalCommand", "服务未提供比对结果")};
    }
    // 不解密控制端的历史或本地密钥。旧配置明确关闭保护或损坏时不能把旧码报告为有效。
    switch (LocalAccessCode::checkConfig(configPath)) {
    case LocalAccessCode::State::Available:
        return {report, {}, report.sync == Sync::Match ? 0 : 9};
    case LocalAccessCode::State::PermissionDenied:
        return {report, QCoreApplication::translate("TerminalCommand", "无权读取本机配置"), 4};
    case LocalAccessCode::State::Disabled:
        return {report, QCoreApplication::translate("TerminalCommand", "旧配置已关闭远程访问保护")};
    default:
        return {report, QCoreApplication::translate("TerminalCommand", "本机配置无法读取或已损坏")};
    }
}
} // namespace

int serviceStatus(const QString& configPath, QString& output)
{
    const auto info = inspect();
    QStringList lines{QCoreApplication::translate("TerminalCommand", "当前应用版本：%1")
                          .arg(QCoreApplication::applicationVersion())};
    Result result;
    switch (info.installation) {
    case Installation::Missing:
        result.reason = QCoreApplication::translate("TerminalCommand", "未安装");
        result.status = 8;
        break;
    case Installation::Denied:
        result.reason = QCoreApplication::translate("TerminalCommand", "权限不足，无法查询服务");
        result.status = 4;
        break;
    case Installation::Unavailable:
        result.reason = QCoreApplication::translate("TerminalCommand", "服务管理器暂不可用");
        break;
    case Installation::Installed:
        lines << QCoreApplication::translate("TerminalCommand", "服务：已安装（%1）").arg(stateName(info.state))
              << QCoreApplication::translate("TerminalCommand", "已安装服务文件版本：%1").arg(installedFile(info));
        if (info.state == SERVICE_RUNNING && info.pid) {
            result = running(info.pid, configPath);
            const auto& report = result.report;
            lines << QCoreApplication::translate("TerminalCommand", "运行中的服务版本：%1").arg(
                report.version.isEmpty() ? QCoreApplication::translate("TerminalCommand", "服务未提供可核验的版本信息")
                                         : report.version);
            if (report.port)
                lines << QCoreApplication::translate("TerminalCommand", "实际监听端口：%1").arg(report.port);
            else if (report.sync == Sync::Match || report.sync == Sync::Different)
                lines << QCoreApplication::translate("TerminalCommand", "实际监听端口：未监听");
        } else {
            result.reason = info.state == SERVICE_RUNNING
                ? QCoreApplication::translate("TerminalCommand", "无法确定运行中的服务进程")
                : QCoreApplication::translate("TerminalCommand", "服务未处于运行状态");
            if (info.state == SERVICE_STOPPED || info.state == SERVICE_PAUSED) result.status = 8;
        }
        break;
    }
    if (info.installation != Installation::Installed)
        lines << QCoreApplication::translate("TerminalCommand", "服务：%1").arg(result.reason);
    const auto sync = result.status == 0 ? QCoreApplication::translate("TerminalCommand", "已同步")
                    : result.status == 9 ? QCoreApplication::translate("TerminalCommand", "不一致")
                    : QCoreApplication::translate("TerminalCommand", "无法核验（%1）").arg(result.reason);
    lines << QCoreApplication::translate("TerminalCommand", "识别码同步状态：%1").arg(sync);
    output = lines.join(QLatin1Char('\n'));
    return result.status;
}
} // namespace TerminalCommand
#endif
