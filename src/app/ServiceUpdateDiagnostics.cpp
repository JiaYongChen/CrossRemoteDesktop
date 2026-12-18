#include "ServiceUpdateDiagnostics.h"

#ifdef Q_OS_WIN
#include <algorithm>
#include <limits>

#include <QtCore/QByteArray>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>
#include <QtCore/QStandardPaths>
#include <QtCore/QUuid>
#include <QtGui/QTextCursor>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QGridLayout>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QStyle>
#include <QtWidgets/QVBoxLayout>

#include "BuildVersion.h"
#include "Console.h"

namespace {
constexpr int MaxLogSize = 1024 * 1024;
constexpr int MaxEventSize = 16384;

// 只收录诊断字段，过滤换行和控制字符，避免异常消息伪造下一条记录。
QString clean(QString value)
{
    static const QRegularExpression controls(QStringLiteral("[\\p{Cc}\\p{Cf}\\p{Zl}\\p{Zp}]+"));
    static const QRegularExpression credential(QStringLiteral(
        "(?i)(password|secret|token|access[ _-]?code|private[ _-]?key|密码|识别码)\\s*[:=：]\\s*.+"));
    return value.left(2048).replace(controls, QStringLiteral(" "))
                .replace(credential, QStringLiteral("\\1=[...]")).trimmed();
}

QStringList processHolders(const QJsonArray& holders)
{
    // 只展示可验证的 PID 和文件名。进程可能已退出，或系统不允许读取映像名。
    static const QRegularExpression invalidName(QStringLiteral("[\\p{Cc}\\p{Cf}\\p{Zl}\\p{Zp}<>:\"|?*=]"));
    QStringList lines;
    QSet<qint64> seen;
    for (const auto& holder : holders) {
        const auto item = holder.toObject();
        const auto pid = item.value("pid").toInteger();
        if (pid <= 0 || pid > std::numeric_limits<quint32>::max() || seen.contains(pid)) continue;
        seen.insert(pid);
        const auto name = QFileInfo(item.value("name").toString()).fileName().trimmed();
        const auto id = QStringLiteral("PID %1").arg(pid);
        if (name.isEmpty() || name.size() > 255 || name.contains(invalidName)) lines << id;
        else lines << name + " (" + id + ')';
    }
    return lines;
}
}

struct ServiceUpdateDiagnostics::Channel {
    Unattended::Pipe pipe;
    QByteArray buffer;
    bool verified = false;
};

ServiceUpdateDiagnostics::ServiceUpdateDiagnostics(Operation operation, const QString& logDirectory)
    : m_operation(operation), m_id(QUuid::createUuid().toString(QUuid::Id128).left(10))
{
    auto directory = logDirectory;
    if (directory.isEmpty()) {
        const auto base = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        if (!base.isEmpty()) directory = QDir(base).filePath(QStringLiteral("logs"));
    }
    if (!directory.isEmpty() && QDir().mkpath(directory)) {
        m_path = QDir(directory).filePath(QStringLiteral("service-update.log"));
        const QFileInfo info(m_path);
        if (info.isSymLink() || info.isJunction()) m_path.clear();
        else if (info.size() >= MaxLogSize) {
            const QString old = m_path + QStringLiteral(".1");
            if (QFileInfo::exists(old)) QFile::remove(old);
            if (!QFile::rename(m_path, old)) m_path.clear();
        }
    }
    const char* action = operation == Operation::Install ? "install" : operation == Operation::Start ? "start"
                       : operation == Operation::Update ? "update" : "inspect";
    append(QStringLiteral("begin %1 release=" UD_RELEASE_VERSION_STR " internal=" UD_FULL_VERSION_STR)
               .arg(QString::fromLatin1(action)));
}

ServiceUpdateDiagnostics::~ServiceUpdateDiagnostics() = default;

QStringList ServiceUpdateDiagnostics::powershellArguments(const QString& script, const QString& source,
    const QString& version, const QString& configuration, const QString& digest, const QString& frontendDigest,
    const QString& providerContract)
{
    // Qt 创建一次性本地管道。提升后的进程只写管道，不接受日志路径，不授予服务器模拟权限。
    const auto name = QStringLiteral("UltraDesktop.Update.") + QUuid::createUuid().toString(QUuid::Id128);
    m_channel = std::make_unique<Channel>();
    const auto path = QStringLiteral("\\\\.\\pipe\\") + name;
    if (!m_channel->pipe.open(path.toStdWString().c_str(),
                              L"D:P(A;;GA;;;SY)(A;;GRGW;;;BA)(A;;GRGW;;;OW)", 131072)) {
        m_channel.reset();
        append(QStringLiteral("warning: diagnostic channel unavailable"));
    }

    // 路径等外部数据不参与命令语法，& 仍由系统按原有执行策略加载已锁定的脚本。
    const QJsonObject data{{"pipe", m_channel ? name : QString{}}, {"script", script}, {"source", source},
        {"action", m_operation == Operation::Install ? "Install" : "Update"}, {"version", version},
        {"configuration", configuration}, {"digest", digest}, {"frontend", frontendDigest},
        {"providerContract", providerContract}};
    const auto payload = QString::fromLatin1(QJsonDocument(data).toJson(QJsonDocument::Compact).toBase64());
    const auto command = QStringLiteral(R"PS(
$ErrorActionPreference = 'Stop'
$p = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('%1')) | ConvertFrom-Json
$writer = $null
$channel = $null
if ($p.pipe) {
    try {
        $channel = [IO.Pipes.NamedPipeClientStream]::new('.', $p.pipe, [IO.Pipes.PipeDirection]::Out,
            [IO.Pipes.PipeOptions]::None, [Security.Principal.TokenImpersonationLevel]::Anonymous)
        $channel.Connect(1000)
        $writer = [IO.StreamWriter]::new($channel, [Text.UTF8Encoding]::new($false))
        $writer.AutoFlush = $true
    } catch { $writer = $null }
}
$result = 0
try {
    $LASTEXITCODE = 0
    & $p.script -Action $p.action -Source $p.source -Configuration $p.configuration -ExpectedVersion $p.version -ExpectedDigest $p.digest -ExpectedFrontendDigest $p.frontend -ProviderContract $p.providerContract -Diagnostics $writer
    $result = $LASTEXITCODE
} catch {
    $result = 1
    $err = $_
    $stage = if ($err.Exception -is [Management.Automation.PSSecurityException]) { 'policy' } else { 'parse' }
    if ($writer) {
        try {
            $writer.WriteLine((@{kind='error';stage=$stage;message=$err.Exception.Message;code=$err.Exception.HResult} | ConvertTo-Json -Compress))
        } catch {}
    }
} finally {
    if ($writer) { try { $writer.Dispose() } catch {} }
    if ($channel) { $channel.Dispose() }
}
exit $result
)PS").arg(payload);
    return {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"), QStringLiteral("-Command"), command};
}

void ServiceUpdateDiagnostics::drain(quint32 pid)
{
    if (!m_channel || !m_channel->pipe.ready()) return;
    auto& channel = *m_channel;
    const auto handle = channel.pipe.handle.value;
    if (!channel.verified) {
        ULONG client{};
        if (!pid || !GetNamedPipeClientProcessId(handle, &client) || client != pid) {
            append(QStringLiteral("warning: unexpected diagnostic client"));
            m_channel.reset();
            return;
        }
        channel.verified = true;
    }
    DWORD available{};
    while (PeekNamedPipe(handle, nullptr, 0, nullptr, &available, nullptr) && available) {
        const auto count = std::min<DWORD>(available, MaxEventSize);
        QByteArray chunk(count, Qt::Uninitialized);
        if (!Unattended::transfer(handle, false, chunk.data(), count, 100)) break;
        channel.buffer += chunk;
        qsizetype end;
        while ((end = channel.buffer.indexOf('\n')) >= 0) {
            if (end <= MaxEventSize) {
                const auto event = QJsonDocument::fromJson(channel.buffer.left(end));
                if (event.isObject()) record(event.object());
            }
            channel.buffer.remove(0, end + 1);
        }
        if (channel.buffer.size() > MaxEventSize) {
            append(QStringLiteral("warning: oversized diagnostic record"));
            m_channel.reset();
            return;
        }
    }
}

QString ServiceUpdateDiagnostics::stageName(const QString& stage)
{
    if (stage == "inspect") return tr("检查服务状态");
    if (stage == "package") return tr("校验应用文件");
    if (stage == "script") return tr("校验更新脚本");
    if (stage == "launch") return tr("启动 Windows PowerShell");
    if (stage == "policy") return tr("检查脚本执行权限");
    if (stage == "parse") return tr("加载更新脚本");
    if (stage == "version") return tr("检查服务版本");
    if (stage == "elevation") return tr("请求管理员权限");
    if (stage == "registration") return tr("检查服务注册信息");
    if (stage == "lock") return tr("获取更新锁");
    if (stage == "inventory") return tr("比对已安装组件");
    if (stage == "inuse") return tr("检查组件占用");
    if (stage == "compatibility") return tr("核验登录组件兼容性");
    if (stage == "stageProvider") return tr("暂存新版登录组件");
    if (stage == "scheduleProvider") return tr("登记重启时替换登录组件");
    if (stage == "pending") return tr("核验待重启的登录组件");
    if (stage == "rebootRequired") return tr("已登记在下次重启时替换登录组件");
    if (stage == "backup") return tr("暂存并备份组件");
    if (stage == "stop") return tr("停止服务");
    if (stage == "replace") return tr("替换服务组件");
    if (stage == "verify") return tr("校验已安装文件");
    if (stage == "start") return tr("启动服务");
    if (stage == "health") return tr("检查服务运行和监听状态");
    if (stage == "frontend") return tr("登记主程序摘要");
    if (stage == "rollback") return tr("恢复原有服务");
    if (stage == "install") return tr("安装服务");
    if (stage == "cleanup") return tr("清理临时文件");
    if (stage == "complete") return tr("完成服务操作");
    return tr("执行服务管理脚本");
}

void ServiceUpdateDiagnostics::append(const QString& line)
{
    if (m_path.isEmpty()) return;
    QFile file(m_path);
    const auto bytes = (QDateTime::currentDateTime().toString(Qt::ISODateWithMs) + " [" + m_id + "] "
                        + line + '\n').toUtf8();
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append) || file.write(bytes) != bytes.size()
        || !file.flush()) m_path.clear();
}

void ServiceUpdateDiagnostics::record(const QJsonObject& event)
{
    const auto kind = event.value("kind").toString();
    if (kind != "stage" && kind != "error" && kind != "warning" && kind != "rollback" && kind != "success")
        return;
    const auto stage = clean(event.value("stage").toString());
    const auto file = clean(event.value("file").toString());
    const auto message = clean(event.value("message").toString());
    const auto probe = event.value("probe").toInt();
    const auto code = event.value("code");
    const auto detail = code.isDouble() ? QString::number(code.toInteger()) : QString{};
    const auto rollback = clean(event.value("rollback").toString());
    const auto backup = clean(event.value("backup").toString());
    const auto line = event.value("line").toInt();
    QStringList holders;
    const bool fileConflict = (code.toInt() == 32 || code.toInt() == 33);
    if (fileConflict && ((kind == "warning" && stage == "inuse")
        || (kind == "error" && (stage == "inventory" || stage == "inuse" || stage == "replace"
                                 || stage == "compatibility")))) {
        holders = processHolders(event.value("holders").toArray());
        if (holders.isEmpty()) holders << tr("未能确认占用进程");
        const auto omitted = event.value("holdersOmitted").toInt();
        if (omitted > 0) holders << tr("另有 %1 个进程未显示").arg(omitted);
    }
    auto entry = kind + " " + stage + " " + stageName(stage);
    if (!file.isEmpty()) entry += " file=" + file;
    if (!holders.isEmpty()) entry += " holders=" + holders.join(QStringLiteral(", "));
    if (!detail.isEmpty()) entry += " code=" + detail;
    if (probe > 0) entry += " probe=" + QString::number(probe);
    if (line > 0) entry += " line=" + QString::number(line);
    if (!rollback.isEmpty()) entry += " rollback=" + rollback;
    if (!backup.isEmpty()) entry += " backup=" + backup;
    if (!message.isEmpty()) entry += " " + message;
    append(entry);

    // 回滚、清理及后续错误不能覆盖第一次失败的现场。
    if (!m_hasError && (kind == "stage" || kind == "error")) {
        if (m_stage != stage || !file.isEmpty()) m_file = file;
        m_stage = stage;
        if (kind == "error") {
            m_hasError = true;
            m_holders = holders;
            m_reason = message;
            m_detailCode = detail;
            if (stage == "compatibility" && fileConflict) {
                m_reason = tr("无法确认原登录组件与新版服务兼容，已保留原有服务组件。");
                if (!message.isEmpty()) m_reason += '\n' + message;
            }
            // 探针返回值独立于 Win32 错误码和管理脚本退出码。原始脚本异常保留在日志中。
            if (stage == "health") {
                switch (probe) {
                case 2: m_reason = tr("服务健康检查参数无效。"); break;
                case 3: m_reason = tr("健康检查程序与待安装的服务版本不一致。"); break;
                case 4: m_reason = tr("无法与正在运行的服务通信。"); break;
                case 5: m_reason = tr("服务返回的健康检查响应不符合当前协议。"); break;
                case 6: m_reason = tr("运行中的服务与安装包版本不一致。"); break;
                case 7: m_reason = tr("服务未在配置的端口上监听。"); break;
                default: break;
                }
            }
        }
    }
    if (!rollback.isEmpty() && m_rollback != "failed") {
        m_rollback = rollback;
        if (rollback == "failed") {
            m_rollbackError = message;
            m_backup = backup;
        }
    }
}

void ServiceUpdateDiagnostics::finish(unsigned long code, bool scriptResult)
{
    m_exitCode = code;
    m_scriptResult = scriptResult;
    m_channel.reset();
    if (scriptResult && code == 23) m_rollback = QStringLiteral("failed");
    auto entry = (scriptResult ? QStringLiteral("end exit=%1") : QStringLiteral("end error=%1")).arg(code);
    if (rebootRequired()) {
        entry += " " + stageName("rebootRequired");
    } else if (code && m_reason.isEmpty()) {
        m_reason = tr("未收到具体错误。请检查 Windows PowerShell 和系统事件日志。");
        append("error " + m_stage + " " + m_reason);
    }
    append(entry);
}

QString ServiceUpdateDiagnostics::logPath() const
{
    return m_path;
}

bool ServiceUpdateDiagnostics::rebootRequired() const
{
    // 只有更新脚本可用此退出码确认已登记重启替换。管道事件本身不能表示成功。
    return m_scriptResult && m_exitCode == ERROR_SUCCESS_REBOOT_REQUIRED
           && (m_operation == Operation::Update || m_operation == Operation::Start)
           && !m_hasError && m_rollback.isEmpty();
}

bool ServiceUpdateDiagnostics::canRetry() const
{
    return m_rollback != "failed" && m_exitCode != 0 && !rebootRequired();
}

QString ServiceUpdateDiagnostics::title() const
{
    switch (m_operation) {
    case Operation::Install: return tr("远程桌面服务安装失败");
    case Operation::Start: return tr("远程桌面服务启动失败");
    case Operation::Update: return tr("远程桌面服务更新失败");
    case Operation::Inspect: return tr("远程桌面服务不可用");
    }
    return {};
}

QList<QPair<QString, QString>> ServiceUpdateDiagnostics::details() const
{
    QList<QPair<QString, QString>> fields{{tr("失败阶段"), stageName(m_stage)}};
    if (!m_file.isEmpty()) fields.append({tr("涉及文件"), m_file});
    if (!m_holders.isEmpty()) fields.append({tr("占用进程"), m_holders.join('\n')});
    fields.append({tr("失败原因"), m_reason});
    if (!m_detailCode.isEmpty() && m_detailCode != QString::number(m_exitCode))
        fields.append({tr("错误码"), m_detailCode});
    fields.append({m_scriptResult ? tr("脚本退出码") : tr("错误码"), QString::number(m_exitCode)});
    if (m_rollback == "failed") {
        fields.append({tr("回滚结果"), tr("回滚未完成。请保留备份并检查服务状态，暂勿重试。")});
        if (!m_rollbackError.isEmpty()) fields.append({tr("回滚错误"), m_rollbackError});
        if (!m_backup.isEmpty()) fields.append({tr("备份目录"), m_backup});
    } else if (m_rollback == "succeeded") {
        fields.append({tr("回滚结果"), tr("已恢复原有状态")});
    } else if (m_rollback == "unneeded") {
        fields.append({tr("回滚结果"), tr("无需回滚")});
    }
    if (m_path.isEmpty()) fields.append({tr("日志"), tr("无法写入服务更新日志。请检查日志目录的写入权限。")});
    return fields;
}

QString ServiceUpdateDiagnostics::summary() const
{
    if (rebootRequired()) return stageName("rebootRequired");
    QStringList lines;
    for (const auto& [label, value] : details()) lines << label + "  " + value;
    return lines.join('\n');
}

bool ServiceUpdateDiagnostics::showFailure(QWidget* parent) const
{
    QDialog dialog(parent);
    dialog.setWindowTitle(title());
    dialog.setMinimumWidth(500);
    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(22, 20, 22, 18);
    layout->setSpacing(18);
    auto* heading = new QHBoxLayout;
    auto* warning = new QLabel(&dialog);
    warning->setPixmap(dialog.style()->standardIcon(QStyle::SP_MessageBoxWarning).pixmap(24, 24));
    heading->addWidget(warning);
    auto* caption = new QLabel(title(), &dialog);
    caption->setStyleSheet(QStringLiteral("font-size: 16px; font-weight: bold;"));
    heading->addWidget(caption, 1);
    layout->addLayout(heading);
    auto* grid = new QGridLayout;
    grid->setVerticalSpacing(9);
    grid->setHorizontalSpacing(20);
    grid->setColumnStretch(1, 1);
    int row = 0;
    for (const auto& [label, value] : details()) {
        grid->addWidget(new QLabel(label, &dialog), row, 0, Qt::AlignTop);
        if (value.size() > 250 || value.count('\n') >= 5) {
            auto* text = new QPlainTextEdit(&dialog);
            text->setPlainText(value);
            text->setReadOnly(true);
            text->setMaximumHeight(110);
            grid->addWidget(text, row, 1);
        } else {
            auto* text = new QLabel(&dialog);
            text->setTextFormat(Qt::PlainText);
            text->setWordWrap(true);
            text->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
            text->setText(value);
            grid->addWidget(text, row, 1);
        }
        ++row;
    }
    layout->addLayout(grid);
    auto* buttons = new QDialogButtonBox(&dialog);
    if (!m_path.isEmpty()) {
        auto* log = buttons->addButton(tr("查看日志"), QDialogButtonBox::ActionRole);
        log->setObjectName("serviceUpdateLog");
        QObject::connect(log, &QPushButton::clicked, &dialog, [this, &dialog] {
            QDialog viewer(&dialog);
            viewer.setWindowTitle(tr("服务更新日志"));
            viewer.resize(760, 450);
            auto* content = new QVBoxLayout(&viewer);
            auto* path = new QLabel(&viewer);
            path->setTextFormat(Qt::PlainText);
            path->setText(QDir::toNativeSeparators(m_path));
            path->setTextInteractionFlags(Qt::TextSelectableByMouse);
            content->addWidget(path);
            auto* logText = new QPlainTextEdit(&viewer);
            logText->setReadOnly(true);
            QFile file(m_path);
            if (file.open(QIODevice::ReadOnly)) {
                if (file.size() > MaxLogSize) file.seek(file.size() - MaxLogSize);
                logText->setPlainText(QString::fromUtf8(file.read(MaxLogSize)));
                logText->moveCursor(QTextCursor::End);
            } else logText->setPlainText(file.errorString());
            content->addWidget(logText);
            auto* close = new QPushButton(tr("关闭"), &viewer);
            QObject::connect(close, &QPushButton::clicked, &viewer, &QDialog::accept);
            content->addWidget(close, 0, Qt::AlignRight);
            viewer.exec();
        });
    }
    if (canRetry()) {
        auto* retry = buttons->addButton(tr("重试"), QDialogButtonBox::AcceptRole);
        retry->setObjectName("serviceUpdateRetry");
        QObject::connect(retry, &QPushButton::clicked, &dialog, &QDialog::accept);
    }
    auto* close = buttons->addButton(tr("关闭"), QDialogButtonBox::RejectRole);
    close->setObjectName("serviceUpdateClose");
    close->setDefault(true);
    QObject::connect(close, &QPushButton::clicked, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    return dialog.exec() == QDialog::Accepted;
}

#endif
