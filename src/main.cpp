#include <signal.h>
#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

#include <QtCore/QCommandLineParser>
#include <QtCore/QDir>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>
#include <QtWidgets/QApplication>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QStyleFactory>
#include <QtWidgets/QSystemTrayIcon>

#include "BuildVersion.h"
#include "app/ConnectionDialog.h"
#include "app/MainWindow.h"
#include "app/TerminalCommand.h"
#include "common/config/AppPaths.h"
#include "common/config/NetworkConstants.h"
#include "common/config/ProfileMigration.h"
#include "common/config/ProtocolConstants.h"
#include "common/config/RuntimeProfile.h"
#include "common/config/SettingsManager.h"
#include "common/config/TranslationUtils.h"
#include "common/data/ConnectionParams.h"
#include "common/error/RdError.h"
#include "common/logging/LoggingCategories.h"
#include "common/network/Protocol.h"
#include "common/theme/IconThemeProvider.h"
#if defined(Q_OS_WIN) && defined(UD_MODE_INSTALLED)
#include "unattended/windows/UpdatePolicy.h"
#endif

// 应用程序信息
const QString APP_VERSION(QString::fromLatin1(APP_VERSION_STR));  // 协议和服务校验继续使用三段技术版本。
const QString APP_NAME = "UltraDesktop";
const QString APP_ORGANIZATION = "UltraDesktop";
const QString APP_DOMAIN = "ultradesktop.com";

// 全局变量用于信号处理
static MainWindow* g_mainWindow = nullptr;

// 信号处理器函数
void signalHandler(int signal) {
    qCInfo(lcApp) << "收到信号:" << signal;

    if ( g_mainWindow ) {
        qCInfo(lcApp) << "通过closeEvent正常关闭应用程序";
        // 通过调用close()来触发closeEvent
        QTimer::singleShot(0, g_mainWindow, &QWidget::close);
    } else {
        qCWarning(lcApp) << "主窗口指针为空，直接退出应用程序";
        QApplication::quit();
    }
}

// 安装信号处理器
void installSignalHandlers() {
    qCInfo(lcApp) << "安装信号处理器";

    // 安装SIGTERM和SIGINT信号处理器
    signal(SIGTERM, signalHandler);
    signal(SIGINT, signalHandler);

    qCInfo(lcApp) << "信号处理器安装完成";
}

// 初始化应用程序设置
void initializeApplication(QApplication& app) {
    // 设置应用程序信息
    app.setApplicationName(APP_NAME);
    app.setApplicationVersion(APP_VERSION);
    app.setOrganizationName(APP_ORGANIZATION);
    app.setOrganizationDomain(APP_DOMAIN);

    // 设置应用程序图标
    app.setWindowIcon(IconThemeProvider::icon("app"));
#ifdef Q_OS_LINUX
    app.setDesktopFileName(QStringLiteral("com.crossremotedesktop.ultradesktop"));
#endif

    // 设置高DPI支持
    // High-DPI scaling is enabled by default in Qt 6
}

// 自定义消息处理器，用于处理相对路径
static QString s_projectRoot;

void customMessageHandler(QtMsgType type, const QMessageLogContext& context, const QString& msg) {
    // ANSI颜色代码
    const char* colorReset = "\033[0m";       // 重置颜色 - Debug
    const char* colorGray = "\033[90m";       // 灰色
    const char* colorGreen = "\033[32m";      // 绿色 - Info
    const char* colorYellow = "\033[33m";     // 黄色 - Warning
    const char* colorRed = "\033[31m";        // 红色 - Critical
    const char* colorBoldRed = "\033[1;31m";  // 粗体红色 - Fatal
    const char* colorCyan = "\033[36m";       // 青色 - 时间戳

    // 获取相对路径
    QString file = context.file ? context.file : "";
    if ( !file.isEmpty() && !s_projectRoot.isEmpty() && file.startsWith(s_projectRoot) ) {
        file = file.mid(s_projectRoot.length());
        if ( file.startsWith("/") ) {
            file = file.mid(1);
        }
    } else if ( !file.isEmpty() ) {
        // 如果无法获取相对路径，只显示文件名
        file = QFileInfo(file).fileName();
    }

    // 格式化时间戳
    QString timestamp = QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss.zzz");

    // 根据类型选择颜色和格式化消息类型
    const char* typeColor;
    QString typeStr;
    switch ( type ) {
        case QtDebugMsg:
            typeStr = "Debug";
            typeColor = colorReset;
            break;
        case QtInfoMsg:
            typeStr = "Info";
            typeColor = colorGreen;
            break;
        case QtWarningMsg:
            typeStr = "Warning";
            typeColor = colorYellow;
            break;
        case QtCriticalMsg:
            typeStr = "Critical";
            typeColor = colorRed;
            break;
        case QtFatalMsg:
            typeStr = "Fatal";
            typeColor = colorBoldRed;
            break;
    }

    // 格式化分类
    QString category = context.category ? context.category : "default";

    // 构建带颜色的完整消息
    QString formattedMsg = QString("%1[%2]%3 %4[%5 %6](%7:%8):%9%10")
        .arg(colorCyan)           // 时间戳颜色
        .arg(timestamp)
        .arg(colorReset)
        .arg(typeColor)           // 类型颜色
        .arg(typeStr)
        .arg(category)
        .arg(file)
        .arg(context.line)
        .arg(msg)
        .arg(colorReset);

    // 输出到标准错误
    fprintf(stderr, "%s\n", formattedMsg.toLocal8Bit().constData());
    fflush(stderr);

    // 如果是Fatal消息，退出程序
    if ( type == QtFatalMsg ) {
        abort();
    }
}

// 初始化日志系统
void initializeLogging(SettingsManager &settings) {
    // 创建日志目录
    const auto logDir = AppPaths::logDirectory();
    if (!logDir.isEmpty()) QDir().mkpath(logDir);

    // 获取项目根目录（用于计算相对路径）
    s_projectRoot = QDir::currentPath();
    // 尝试找到src目录作为参考点
    QString srcPath = QString(__FILE__);
    int srcIndex = srcPath.indexOf("/src/");
    if ( srcIndex > 0 ) {
        s_projectRoot = srcPath.left(srcIndex);
    }

    // 安装自定义消息处理器
    qInstallMessageHandler(customMessageHandler);

    // 配置日志系统（支持配置覆盖）
    // Logger已迁移到QLoggingCategory
    QString configuredLevel = settings.getString("Logging/level", "debug");
    // QLoggingCategory不支持动态设置级别和文件输出
    // 日志文件输出需要通过自定义消息处理器实现

    // 应用 Qt 分类日志规则（优先环境变量 QT_LOGGING_RULES，其次配置项 Logging/rules）
    const QByteArray envRules = qgetenv("QT_LOGGING_RULES");
    QString rules = envRules.isEmpty() ? settings.getString("Logging/rules") : QString::fromUtf8(envRules);

    // 如果没有配置规则，设置默认的debug规则
    if ( rules.isEmpty() ) {
        rules = "*.debug=true\nqt.*.debug=false";
    }

    QLoggingCategory::setFilterRules(rules);

    // 安装Qt消息处理器以捕获qDebug()等消息
    // QLoggingCategory自动处理消息;

    qCInfo(lcApp) << "Application started";
    qCInfo(lcApp) << "Application version" << "release=" UD_RELEASE_VERSION_STR << "internal=" UD_FULL_VERSION_STR;
    qCInfo(lcApp) << "Qt Version:" << qVersion();

    // 测试日志输出
    qCInfo(lcApp) << "Logger initialized and message routing verified";
    // 打印有效日志级别与规则，便于诊断
    if ( !rules.isEmpty() ) {
        qCDebug(lcApp) << "Effective QT_LOGGING_RULES:" << rules;
    } else {
        qCDebug(lcApp) << "Effective QT_LOGGING_RULES: (none)";
    }
}

// 加载翻译文件
void loadTranslations(QApplication& app, SettingsManager &settings) {
    initTranslation(app, settings);
}

// 应用样式
void applyStyles(QApplication& app) {
    // 始终使用 Fusion 样式作为基础
    app.setStyle(QStyleFactory::create("Fusion"));

    // 主题 QSS 由 MainWindow::applyTheme() 在构造时加载
    // 此处仅设 Fusion 基础样式（留空 QSS，让 MainWindow 接管）
    app.setStyleSheet(QString());
}

static QString migrationError(ProfileMigration::Step step) {
    using ProfileMigration::Step;
    switch (step) {
    case Step::Destination:
        return QObject::tr("无法创建或访问数据目录。请检查路径、目录归属及当前账户的读写权限。");
    case Step::Owner:
        return QObject::tr("无法确认旧数据的所有者。请使用原 Windows 账户启动。");
    case Step::Proof:
        return QObject::tr("旧数据归管理员组所有。找不到可供当前账户验证的旧识别码或设备身份，已停止迁移。");
    case Step::AccessDenied:
        return QObject::tr("Windows 拒绝访问以下路径。请确认当前账户可以读取旧数据并写入目标目录。");
    case Step::Lock:
        return QObject::tr("无法锁定迁移目录。请关闭其他程序实例并检查写入权限。");
    case Step::Marker:
        return QObject::tr("无法核验或保存迁移完成标记。请检查标记文件和目录权限。");
    case Step::Read:
        return QObject::tr("无法读取迁移文件。请检查文件是否被占用或在迁移期间发生变化。");
    case Step::Validate:
        return QObject::tr("旧文件格式无效或当前账户无法解密。请核对原文件和登录账户。");
    case Step::Conflict:
        return QObject::tr("新旧数据目录中的身份、配置或历史记录存在冲突。已保留两份数据，请核对后再启动。");
    case Step::Write:
        return QObject::tr("无法写入迁移文件。请检查目标目录权限和磁盘空间。");
    case Step::Unsafe:
    case Step::None:
        return QObject::tr("无法核验迁移路径。请检查访问权限、链接和文件类型。");
    }
    return {};
}

static ProfileMigration::Result prepareUserData(ProfileMigration::Issue& issue) {
    using ProfileMigration::Result;
    issue = {ProfileMigration::Step::Destination, AppPaths::dataDirectory()};
    QString invalidEntry;
    if (!AppPaths::checkDataDirectory(true, &invalidEntry)) {
        if (!invalidEntry.isEmpty()) issue = {ProfileMigration::Step::Unsafe, invalidEntry};
        return Result::Unsafe;
    }
    const auto app = QCoreApplication::applicationDirPath();
#if defined(Q_OS_WIN) && defined(UD_MODE_INSTALLED)
    const auto sid = AppPaths::currentSid();
    if (sid.isEmpty()) return Result::Unsafe;
    // LocalAppData can itself contain a pre-MSI identity. Treat it as the
    // destination, never as a second source or a reason to rotate credentials.
    return ProfileMigration::migrate(app + "/Data/users/" + sid, AppPaths::dataDirectory(),
        [](const QString& source) {
            if (!AppPaths::safeChain(source)) return false;
            if (!QFileInfo::exists(source)) return true;
            using namespace Unattended::UpdatePolicy;
            const auto registered = registeredDeployment();
            const auto image = QCoreApplication::applicationFilePath();
            const auto digest = registeredFrontend();
            return !registered.development() && registered.matchesFrontend(image)
                && digest.size() == 32 && digest == frontendDigest(image);
        }, &issue);
#elif defined(UD_MODE_DEVELOPMENT)
    // Never scan a portable copy's Data directory or a different build tree.
    const auto builtIn = QString::fromUtf8(UD_DEVELOPMENT_BIN);
    if (QDir(app) != QDir(builtIn)) return Result::Success;
#ifdef Q_OS_WIN
    const auto source = app + "/Data";
#else
    const auto source = app;
#endif
    return ProfileMigration::migrate(source, AppPaths::dataDirectory(), [](const QString& path) {
        if (!AppPaths::safeChain(path)) return false;
#ifdef Q_OS_WIN
        // The development migration verifies the owner and the account's
        // encrypted records together, before publishing any data.
        return true;
#else
        const auto config = QDir(path).filePath(QStringLiteral("config.json"));
        return !QFileInfo::exists(config) || QFileInfo(config).ownerId() == ::geteuid();
#endif
    }, &issue);
#else
    Q_UNUSED(app)
    return Result::Success;
#endif
}

int main(int argc, char* argv[]) {
    // 查询和帮助必须在图形平台、日志、配置迁移以及服务管理之前退出。
    if (TerminalCommand::requested(argc, argv)) return TerminalCommand::run(argc, argv);
#if defined(Q_OS_WIN) && !defined(QT_DEBUG)
    if (TerminalCommand::launchDetachedGui()) return 0;
#endif
    int result = 0;

    // ── QApplication 内层作用域：离开时正常析构以清理主线程 QThreadStorage ──
    {
        QApplication app(argc, argv);
        qRegisterMetaType<ClipboardMessage>();
        qRegisterMetaType<CursorMessage>();
        initializeApplication(app);

        app.setQuitOnLastWindowClosed(false);
        qCInfo(lcApp) << "setQuitOnLastWindowClosed(false) applied to prevent auto-quit when closing last window";

        QCommandLineParser parser;
        TerminalCommand::addOptions(parser);
        parser.process(app);

        try {
            // 1. 创建 SettingsManager（最先——后续所有组件依赖它）
            ProfileMigration::Issue issue;
            if (prepareUserData(issue) != ProfileMigration::Result::Success) {
                QMessageBox error(QMessageBox::Critical, APP_NAME, migrationError(issue.step));
                error.setTextFormat(Qt::PlainText);
                error.setInformativeText(QDir::toNativeSeparators(issue.path));
                error.exec();
                return 1;
            }
            SettingsManager settings;
            const bool configLoaded = settings.load() && settings.initializeAccessCode();

            // 2. 初始化日志（读取 Logging/level, Logging/rules）
            initializeLogging(settings);
            if (!configLoaded) {
                qCCritical(lcApp) << "Could not load settings or initialize the local access code";
            }

            // 3. 加载翻译（读取 General/language）
            loadTranslations(app, settings);

            applyStyles(app);

            MainWindow window(&settings);
            g_mainWindow = &window;
            installSignalHandlers();

            // 开机自启动：跳过显示主窗口，直接进入托盘模式
            if (RuntimeProfile::portable() || RuntimeProfile::development()
                || !settings.getBool("General/startWithSystem", false)
                || !QSystemTrayIcon::isSystemTrayAvailable()) {
                window.show();
            }

            if (parser.isSet("connect")) {
                QString connectTo = parser.value("connect");
                QString host;
                int port = 0;
                ConnectionDialog::parseHostPort(connectTo.trimmed(), NetworkConstants::DefaultServerPort, host, port);
                if (!host.isEmpty() && port > 0 && port <= 65535) {
                    QTimer::singleShot(1000, &window, [&window, host, port] {
                        window.connectToHostDirectly(ConnectionParams{host, port});
                    });
                } else {
                    qCWarning(lcApp) << "Invalid host or port in connect option";
                }
            }

            qCInfo(lcApp) << "Application initialized successfully";
            result = app.exec();

            g_mainWindow = nullptr;
            settings.save();
            qCInfo(lcApp) << "应用程序即将退出";
            qCInfo(lcServer) << "Application exiting with code:" << result;

            window.gracefulShutdown();
            QThreadPool::globalInstance()->waitForDone(3000);

            // ─────────────────────────────────────────────────────────
            // 跳过 QApplication 静态析构，解决终端挂死问题。
            // （NVIDIA 472.12 驱动 QWindowsScreen 析构阶段挂死）
            //
            // 副作用：主线程 QThreadStorage 条目在 CRT 清理时报
            // "destroyed before end of thread"，属于无害警告。
            // ─────────────────────────────────────────────────────────
            std::_Exit(result);

        } catch ( const std::exception& e ) {
            QString errorMsg = QString("Unhandled exception: %1").arg(e.what());
            qCCritical(lcApp) << errorMsg;
            QMessageBox::critical(nullptr, APP_NAME,
                QObject::tr("发生严重错误：%1").arg(e.what()));
            result = -1;
        } catch ( ... ) {
            qCCritical(lcApp) << "Unknown exception occurred";
            QMessageBox::critical(nullptr, APP_NAME,
                QObject::tr("发生未知错误，应用程序将退出。"));
            result = -1;
        }
    }
}
