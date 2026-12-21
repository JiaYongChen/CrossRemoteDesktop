#include "TerminalCommand.h"

#include <cstdio>
#include <string>

#include <QtCore/QByteArray>
#include <QtCore/QCommandLineOption>
#include <QtCore/QCoreApplication>
#include <QtCore/QLocale>
#include <QtCore/QTranslator>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

#include "BuildVersion.h"
#include "common/config/AppPaths.h"
#include "common/config/LocalAccessCode.h"
#include "common/config/RuntimeProfile.h"
#ifdef Q_OS_WIN
#include "TerminalServiceStatus.h"
#endif

namespace TerminalCommand {
namespace {
constexpr auto ServiceStatus = QLatin1StringView("--service-status");
constexpr auto ShowCode = QLatin1StringView("--show-access-code");

bool helpOption(QLatin1StringView arg)
{
    return arg == "--help" || arg == "-h" || arg == "-?" || arg == "--help-all";
}

bool versionOption(QLatin1StringView arg)
{
    return arg == "--version" || arg == "-v";
}

// 优先保留调用者的重定向。若未继承有效句柄，仅尝试连接父进程控制台。
bool writeLine(QString text, bool error = false)
{
#ifdef Q_OS_WIN
    const DWORD stream = error ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE;
    auto handle = GetStdHandle(stream);
    if (!handle || handle == INVALID_HANDLE_VALUE || GetFileType(handle) == FILE_TYPE_UNKNOWN) {
        if (!AttachConsole(ATTACH_PARENT_PROCESS) && GetLastError() != ERROR_ACCESS_DENIED) return false;
        handle = GetStdHandle(stream);
    }
    if (!handle || handle == INVALID_HANDLE_VALUE) return false;
    DWORD mode = 0;
    DWORD count = 0;
    if (GetConsoleMode(handle, &mode)) {
        text.replace(QLatin1Char('\n'), QStringLiteral("\r\n"));
        text += QStringLiteral("\r\n");
        const auto size = static_cast<DWORD>(text.size());
        return WriteConsoleW(handle, text.utf16(), size, &count, nullptr) && count == size;
    }
    const auto bytes = (text + QLatin1Char('\n')).toUtf8();
    const auto size = static_cast<DWORD>(bytes.size());
    return WriteFile(handle, bytes.constData(), size, &count, nullptr) && count == size;
#else
    const auto bytes = (text + QLatin1Char('\n')).toUtf8();
    auto* stream = error ? stderr : stdout;
    const auto size = static_cast<size_t>(bytes.size());
    return std::fwrite(bytes.constData(), 1, size, stream) == size && std::fflush(stream) == 0;
#endif
}

int fail(int status, const QString& message)
{
    writeLine(message, true);
    return status;
}

int showCode(const QString& configPath, const QString& codePath)
{
    using LocalAccessCode::State;
    const auto result = LocalAccessCode::query(configPath, codePath);
    switch (result.state) {
    case State::Uninitialized:
        return fail(2, QCoreApplication::translate("TerminalCommand", "本机识别码尚未初始化。请先在本机启动 UltraDesktop 完成设置。"));
    case State::Disabled:
        return fail(3, QCoreApplication::translate("TerminalCommand", "远程访问保护已关闭，不能显示旧识别码。"));
    case State::PermissionDenied:
        return fail(4, QCoreApplication::translate("TerminalCommand", "权限不足。请使用设置本机识别码的用户账户查询。"));
    case State::ReadError:
        return fail(5, QCoreApplication::translate("TerminalCommand", "无法读取本机配置或识别码记录。请检查文件是否完整。"));
    case State::DecryptionFailed:
        return fail(6, QCoreApplication::translate("TerminalCommand", "本机识别码无法解密或不符合新规则。请使用原账户启动主程序完成迁移或恢复。"));
    case State::Available:
        break;
    }

    // 合法的迁移值可能包含终端控制序列。拒绝原样执行，也不擅自替换字符。
    const auto code = result.record.mid(1);
    for (const auto ch : code) {
        if (ch.category() == QChar::Other_Control || ch == QChar::LineSeparator || ch == QChar::ParagraphSeparator)
            return fail(7, QCoreApplication::translate("TerminalCommand", "识别码含有终端控制字符，请在应用界面查看。"));
    }
    if (!writeLine(code))
        return fail(7, QCoreApplication::translate("TerminalCommand", "无法输出识别码，请在终端中运行此命令。"));
    return 0;
}
} // namespace

bool requested(int argc, char* argv[])
{
    for (int i = 1; i < argc; ++i) {
        const QLatin1StringView arg(argv[i]);
        if (arg.startsWith(ShowCode) || arg.startsWith(ServiceStatus)
            || helpOption(arg) || versionOption(arg)) return true;
    }
    return false;
}

#if defined(Q_OS_WIN) && !defined(QT_DEBUG)
bool launchDetachedGui()
{
    DWORD processes[2]{};
    if (GetConsoleProcessList(processes, 2) > 1) {
        // 与终端共享控制台时，单独的 FreeConsole 不能解除外壳对当前进程的等待。
        // 使用原程序路径和完整 Unicode 参数启动图形进程。子进程不继承控制台。
        std::wstring path(32768, L'\0');
        const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length && length < path.size()) {
            std::wstring command(GetCommandLineW());
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            PROCESS_INFORMATION child{};
            if (CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, FALSE,
                               DETACHED_PROCESS, nullptr, nullptr, &startup, &child)) {
                CloseHandle(child.hThread);
                CloseHandle(child.hProcess);
                return true;
            }
        }
    }
    // 旧版 Windows 可能为双击启动的程序新建控制台。启动子进程失败时也在本进程打开界面。
    FreeConsole();
    return false;
}
#endif

void addOptions(QCommandLineParser& parser)
{
    parser.setApplicationDescription(QCoreApplication::translate("TerminalCommand", "UltraDesktop 跨平台远程桌面"));
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption(QCommandLineOption({QStringLiteral("c"), QStringLiteral("connect")},
        QCoreApplication::translate("TerminalCommand", "自动连接到指定的主机"), QStringLiteral("host:port")));
#ifdef Q_OS_WIN
    parser.addOption(QCommandLineOption(QString(ServiceStatus.sliced(2)),
        QCoreApplication::translate("TerminalCommand", "只读查询本机 Windows 服务状态、版本和实际监听端口。")));
#endif
    parser.addOption(QCommandLineOption(QString(ShowCode.sliced(2)),
        QCoreApplication::translate("TerminalCommand", "仅显示当前用户的本机识别码并退出。请单独使用，注意保护终端输出。")));
}

int run(int argc, char* argv[], const QString& configPath, const QString& codePath)
{
    // 在 Qt 处理参数前确认仅有一个选项，禁止 --connect、重复查询或其它参数触发输出。
    const auto option = argc == 2 ? QByteArray(argv[1]) : QByteArray{};
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("UltraDesktop"));
    app.setApplicationVersion(QString::fromLatin1(APP_VERSION_STR));
    QTranslator translator;
    if (QLocale::system().language() != QLocale::Chinese
        && translator.load(QStringLiteral("en_US"), app.applicationDirPath() + "/translations"))
        app.installTranslator(&translator);

    const QLatin1StringView arg(option);
    if (helpOption(arg)) {
        QCommandLineParser parser;
        addOptions(parser);
        QString help = parser.helpText();
        if (help.endsWith('\n')) help.chop(1);
        return writeLine(help) ? 0 : 7;
    }
    if (versionOption(arg)) {
        const auto version = QStringLiteral(" " UD_RELEASE_VERSION_STR " (internal " UD_FULL_VERSION_STR ")");
        return writeLine(app.applicationName() + version) ? 0 : 7;
    }
#ifdef Q_OS_WIN
    if (arg == ServiceStatus) {
        if (RuntimeProfile::temporary()) {
            return fail(8, QCoreApplication::translate("TerminalCommand", "当前版本使用临时被控，不使用系统服务。"));
        }
        if (configPath.isEmpty() && !AppPaths::checkDataDirectory(false))
            return fail(5, QCoreApplication::translate("TerminalCommand", "无法安全读取当前版本的数据目录。"));
        QString output;
        const auto status = serviceStatus(configPath.isEmpty() ? AppPaths::configFile() : configPath,
                                          output);
        return writeLine(output) ? status : 7;
    }
#endif
    if (arg != ShowCode)
        return fail(1, QCoreApplication::translate("TerminalCommand", "命令行参数无效。查询选项须单独使用，请运行 --help 查看用法。"));

    if (!configPath.isEmpty()) return showCode(configPath, codePath);
    const auto userFile = LocalAccessCode::userFile();
#ifdef Q_OS_WIN
    if (userFile.isEmpty() || !AppPaths::checkDataDirectory(false))
        return fail(5, QCoreApplication::translate("TerminalCommand", "无法安全读取当前版本的数据目录。"));
#endif
    return showCode(AppPaths::configFile(), userFile);
}
} // namespace TerminalCommand
