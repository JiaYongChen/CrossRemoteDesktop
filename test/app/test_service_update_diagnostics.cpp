#include <QtCore/QByteArray>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QObject>
#include <QtCore/QProcess>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QTemporaryDir>
#include <QtCore/QTimer>
#include <QtTest/QTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QPushButton>

#include "BuildVersion.h"
#include "app/ServiceUpdateDiagnostics.h"

namespace {
using Operation = ServiceUpdateDiagnostics::Operation;

const auto Component = QStringLiteral("UltraDesktopAgent.exe");
const auto Failure = QStringLiteral("<b>组件占用 & fixture</b>");
const auto Holder = QStringLiteral("FixtureHost.exe (PID 3141)");
const auto RollbackFailure = QStringLiteral("fixture restore failed");
const auto Backup = QStringLiteral(R"(C:\Program Files\UltraDesktop Unattended\.update-fixture)");

void recordFailure(ServiceUpdateDiagnostics& diagnostics, bool rollbackFailed)
{
    diagnostics.record({{"kind", "stage"}, {"stage", "replace"}, {"file", Component}});
    diagnostics.record({{"kind", "error"}, {"stage", "replace"}, {"file", Component},
                        {"holders", QJsonArray{QJsonObject{{"pid", 3141}, {"name", "FixtureHost.exe"}}}},
                        {"message", Failure}, {"code", 32}, {"line", 41875}});
    diagnostics.record({{"kind", "stage"}, {"stage", "rollback"}});
    if (rollbackFailed) {
        diagnostics.record({{"kind", "rollback"}, {"stage", "rollback"}, {"rollback", "failed"},
                            {"message", RollbackFailure}, {"backup", Backup}});
    } else {
        diagnostics.record({{"kind", "rollback"}, {"stage", "rollback"}, {"rollback", "succeeded"}});
    }
    diagnostics.finish(rollbackFailed ? 23 : 1);
}
} // namespace

class ServiceUpdateDiagnosticsTest : public QObject {
    Q_OBJECT

private slots:
    void originalFailureSurvivesRollback()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        for (const bool failed : {false, true}) {
            ServiceUpdateDiagnostics diagnostics(Operation::Update, dir.path());
            recordFailure(diagnostics, failed);
            const auto summary = diagnostics.summary();
            QVERIFY(summary.contains(Component));
            QVERIFY(summary.contains(Holder));
            QVERIFY(summary.contains(Failure));
            QVERIFY(summary.contains("32"));
            QCOMPARE(summary.contains(RollbackFailure), failed);
            QCOMPARE(summary.contains(Backup), failed);
            QCOMPARE(diagnostics.canRetry(), !failed);

            QFile log(diagnostics.logPath());
            QVERIFY2(log.open(QIODevice::ReadOnly), qPrintable(log.errorString()));
            const auto text = QString::fromUtf8(log.readAll());
            QVERIFY(text.contains("begin update release=" UD_RELEASE_VERSION_STR " internal=" UD_FULL_VERSION_STR));
            QVERIFY(text.contains(Component));
            QVERIFY(text.contains("holders=" + Holder));
            QVERIFY(text.contains(Failure));
            QVERIFY(text.contains("line=41875"));
            QVERIFY(text.contains("error replace"));
            QVERIFY(text.contains(failed ? "rollback=failed" : "rollback=succeeded"));
            if (failed) {
                QVERIFY(text.indexOf(RollbackFailure) > text.indexOf(Failure));
                QVERIFY(text.contains(Backup));
            }
        }
    }

    void incompatibleProviderRetainsLockDetails()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ServiceUpdateDiagnostics diagnostics(Operation::Update, dir.path());
        diagnostics.record({{"kind", "error"}, {"stage", "compatibility"},
                            {"file", "UltraDesktopCredentialProvider.dll"}, {"code", 33},
                            {"holders", QJsonArray{QJsonObject{{"pid", 2718}, {"name", "LogonUI.exe"}}}},
                            {"message", Failure}});
        diagnostics.finish(1);
        QVERIFY(!diagnostics.rebootRequired());
        QVERIFY(diagnostics.canRetry());
        QVERIFY(diagnostics.summary().contains("无法确认原登录组件与新版服务兼容，已保留原有服务组件。"));
        QFile log(diagnostics.logPath());
        QVERIFY(log.open(QIODevice::ReadOnly));
        for (const auto& output : {QString::fromUtf8(log.readAll()), diagnostics.summary()}) {
            QVERIFY(output.contains("核验登录组件兼容性"));
            QVERIFY(output.contains("UltraDesktopCredentialProvider.dll"));
            QVERIFY(output.contains("LogonUI.exe (PID 2718)"));
            QVERIFY(output.contains("33"));
            QVERIFY(output.contains(Failure));
        }
    }

    void rebootRequiredOnlyOnSuccessfulUpdate()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        // 即使诊断管道不可用，也能可信地识别脚本退出码。
        for (const auto operation : {Operation::Start, Operation::Update, Operation::Inspect, Operation::Install}) {
            ServiceUpdateDiagnostics diagnostics(operation, dir.path());
            QVERIFY(!diagnostics.rebootRequired());
            diagnostics.finish(3010);
            const bool deferred = operation == Operation::Update || operation == Operation::Start;
            QCOMPARE(diagnostics.rebootRequired(), deferred);
            QCOMPARE(diagnostics.canRetry(), !deferred);
            QCOMPARE(diagnostics.summary().contains("已登记在下次重启时替换登录组件"), deferred);
        }
        ServiceUpdateDiagnostics systemError(Operation::Update, dir.path());
        systemError.record({{"kind", "success"}, {"stage", "rebootRequired"}});
        QVERIFY(!systemError.rebootRequired());
        systemError.finish(3010, false);
        QVERIFY(!systemError.rebootRequired());
        QVERIFY(systemError.canRetry());

        ServiceUpdateDiagnostics error(Operation::Update, dir.path());
        error.record({{"kind", "error"}, {"stage", "scheduleProvider"}});
        error.record({{"kind", "stage"}, {"stage", "cleanup"}});
        error.finish(3010);
        QVERIFY(!error.rebootRequired());
        QVERIFY(error.summary().contains("登记重启时替换登录组件"));

        ServiceUpdateDiagnostics rollback(Operation::Update, dir.path());
        rollback.record({{"kind", "rollback"}, {"stage", "rollback"}, {"rollback", "failed"}});
        rollback.finish(3010);
        QVERIFY(!rollback.rebootRequired());
        QVERIFY(!rollback.canRetry());
    }

    void multipleProcessHolders()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ServiceUpdateDiagnostics diagnostics(Operation::Update, dir.path());
        const QJsonArray holders{
            QJsonObject{{"pid", 3141}, {"name", R"(C:\sensitive\FixtureHost.exe)"}},
            QJsonObject{{"pid", 3141}, {"name", "ignored-duplicate.exe"}},
            QJsonObject{{"pid", 2718}, {"name", ""}},
            QJsonObject{{"pid", 1234}, {"name", "ignored\r\nforged=entry"}},
            QJsonObject{{"pid", -1}, {"name", "ignored-invalid.exe"}},
            QJsonObject{{"pid", 4294967296LL}, {"name", "ignored-overflow.exe"}}};
        diagnostics.record({{"kind", "error"}, {"stage", "inventory"}, {"file", Component},
                            {"message", Failure}, {"code", 33}, {"holders", holders}, {"holdersOmitted", 2}});
        diagnostics.finish(1);
        const auto summary = diagnostics.summary();
        QVERIFY(summary.contains(Holder + "\nPID 2718\nPID 1234\n另有 2 个进程未显示"));
        QVERIFY(summary.contains(Failure));
        QFile log(diagnostics.logPath());
        QVERIFY(log.open(QIODevice::ReadOnly));
        const auto text = QString::fromUtf8(log.readAll());
        QVERIFY(text.contains("holders=" + Holder + ", PID 2718, PID 1234, 另有 2 个进程未显示 code=33"));
        for (const auto& output : {text, summary}) {
            QVERIFY(!output.contains("sensitive"));
            QVERIFY(!output.contains("ignored"));
            QVERIFY(!output.contains("forged"));
        }
    }

    void unknownHolderDoesNotHideFailure()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ServiceUpdateDiagnostics diagnostics(Operation::Update, dir.path());
        diagnostics.record({{"kind", "error"}, {"stage", "inuse"}, {"file", Component},
                            {"message", Failure}, {"code", 32}, {"holders", QJsonArray{}}});
        diagnostics.finish(1);
        QVERIFY(diagnostics.canRetry());
        QFile log(diagnostics.logPath());
        QVERIFY(log.open(QIODevice::ReadOnly));
        for (const auto& output : {QString::fromUtf8(log.readAll()), diagnostics.summary()}) {
            QVERIFY(output.contains("未能确认占用进程"));
            QVERIFY(output.contains(Failure));
            QVERIFY(output.contains("32"));
        }

        ServiceUpdateDiagnostics denied(Operation::Update, dir.path());
        denied.record({{"kind", "error"}, {"stage", "inuse"}, {"message", Failure}, {"code", 5},
                       {"holders", QJsonArray{QJsonObject{{"pid", 3141}, {"name", "FixtureHost.exe"}}}}});
        denied.finish(1);
        QVERIFY(!denied.summary().contains("占用进程"));
        QVERIFY(!denied.summary().contains(Holder));
    }

    void diagnosticTextIsSanitized()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ServiceUpdateDiagnostics diagnostics(Operation::Start, dir.path());
        diagnostics.record({{"kind", "error"}, {"stage", "start"},
                            {"message", "fixture\r\nnext token=private-fixture"},
                            {"unexpected", "ignored-fixture"}});
        diagnostics.finish(1);
        QFile log(diagnostics.logPath());
        QVERIFY(log.open(QIODevice::ReadOnly));
        const auto text = QString::fromUtf8(log.readAll());
        for (const auto& output : {text, diagnostics.summary()}) {
            QVERIFY(output.contains("fixture next"));
            QVERIFY(!output.contains("private-fixture"));
            QVERIFY(!output.contains("ignored-fixture"));
        }
    }

    void stageAndExitCodeWhenDetailsAreMissing()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ServiceUpdateDiagnostics unknown(Operation::Update, dir.path());
        unknown.finish(1);
        QVERIFY(!unknown.summary().isEmpty());
        QVERIFY(unknown.summary().contains('1'));
        QVERIFY(unknown.canRetry());

        ServiceUpdateDiagnostics health(Operation::Update, dir.path());
        health.record({{"kind", "stage"}, {"stage", "health"}});
        health.finish(1);
        QVERIFY(health.summary() != unknown.summary());
        QVERIFY(health.canRetry());

        // 即使脚本没能发回回滚详情，退出码 23 也必须独立阻止重试。
        ServiceUpdateDiagnostics rollback(Operation::Update, dir.path());
        rollback.finish(23);
        QVERIFY(!rollback.canRetry());
        QVERIFY(!rollback.summary().isEmpty());
    }

    void unavailableLogDoesNotHideFailure()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile occupied(dir.filePath("not-a-directory"));
        QVERIFY(occupied.open(QIODevice::WriteOnly));
        occupied.close();
        ServiceUpdateDiagnostics diagnostics(Operation::Install, occupied.fileName());
        diagnostics.record({{"kind", "error"}, {"stage", "package"}, {"message", Failure}});
        diagnostics.finish(1);
        QVERIFY(diagnostics.logPath().isEmpty());
        QVERIFY(diagnostics.summary().contains(Failure));
        QVERIFY(diagnostics.canRetry());
    }

    void failureDialog_data()
    {
        QTest::addColumn<bool>("rollbackFailed");
        QTest::addColumn<bool>("requestRetry");
        QTest::newRow("close") << false << false;
        QTest::newRow("retry") << false << true;
        QTest::newRow("rollback-failed") << true << false;
    }

    void failureDialog()
    {
        QFETCH(bool, rollbackFailed);
        QFETCH(bool, requestRetry);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ServiceUpdateDiagnostics diagnostics(Operation::Update, dir.path());
        recordFailure(diagnostics, rollbackFailed);
        bool foundPlainText = false;
        bool foundHolder = false;
        bool hasClose = false;
        bool hasLog = false;
        bool hasRetry = false;
        bool readLog = false;
        QObject context;
        QTimer::singleShot(0, &context, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!dialog) return;
            const auto labels = dialog->findChildren<QLabel*>();
            for (const auto* label : labels) {
                if (label->text().contains(Failure) && label->textFormat() == Qt::PlainText)
                    foundPlainText = true;
                if (label->text() == Holder && label->textFormat() == Qt::PlainText)
                    foundHolder = true;
            }
            auto* close = dialog->findChild<QPushButton*>("serviceUpdateClose");
            auto* log = dialog->findChild<QPushButton*>("serviceUpdateLog");
            auto* retry = dialog->findChild<QPushButton*>("serviceUpdateRetry");
            hasClose = close && close->isEnabled();
            hasLog = log && log->isEnabled();
            hasRetry = retry != nullptr;
            if (hasLog) {
                QTimer::singleShot(0, dialog, [&readLog] {
                    auto* viewer = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                    if (!viewer) return;
                    auto* content = viewer->findChild<QPlainTextEdit*>();
                    readLog = content && content->isReadOnly() && content->toPlainText().contains(Failure)
                              && content->toPlainText().contains(Holder);
                    viewer->accept();
                });
                log->click();
            }
            auto* button = requestRetry ? retry : close;
            if (button && button->isEnabled()) button->click();
            else dialog->reject();
        });
        const bool retry = diagnostics.showFailure(nullptr);
        QVERIFY(foundPlainText);
        QVERIFY(foundHolder);
        QVERIFY(hasClose && hasLog);
        QVERIFY(readLog);
        QCOMPARE(hasRetry, !rollbackFailed);
        QCOMPARE(retry, requestRetry);
    }

    void powershellReportsResultThroughPipe_data()
    {
        QTest::addColumn<bool>("deferred");
        QTest::newRow("busy") << false;
        QTest::newRow("deferred") << true;
    }

    void powershellReportsResultThroughPipe()
    {
        QFETCH(bool, deferred);
        // 仅执行临时替身，验证生产参数转义、进程间传输和脚本退出码。
        QTemporaryDir dir(QDir::temp().filePath("UltraDesktop 'fixture' XXXXXX"));
        QVERIFY(dir.isValid());
        QFile script(dir.filePath("test 'update'.ps1"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        QByteArray body = R"PS(param(
    [IO.TextWriter]$Diagnostics, [string]$Action, [string]$Source,
    [string]$ExpectedVersion, [string]$Configuration,
    [string]$ExpectedDigest, [string]$ExpectedFrontendDigest, [string]$ProviderContract
)
if ($Action -cne 'Update' -or $Source -ne $PSScriptRoot -or
    $ExpectedVersion -ne '5.0.0' -or $Configuration -ne 'Debug' -or
    $ExpectedDigest -cne ('a' * 64) -or $ExpectedFrontendDigest -cne ('b' * 64) -or
    $ProviderContract -cne ('c' * 64)) { exit 42 }
)PS";
        if (deferred) {
            body += R"PS(
$Diagnostics.WriteLine('{"kind":"warning","stage":"inuse","file":"UltraDesktopCredentialProvider.dll","code":32,"holders":[{"pid":2718,"name":"LogonUI.exe"}]}')
$Diagnostics.WriteLine('{"kind":"success","stage":"rebootRequired","file":"UltraDesktopCredentialProvider.dll"}')
$Diagnostics.Flush()
exit 3010
)PS";
        } else {
            body += R"PS(
$Diagnostics.WriteLine('{"kind":"error","stage":"inuse","file":"UltraDesktopAgent.exe","message":"pipe fixture busy","code":32,"holders":[{"pid":3141,"name":"FixtureHost.exe"}]}')
$Diagnostics.Flush()
exit 1
)PS";
        }
        QCOMPARE(script.write(body), body.size());
        script.close();

        ServiceUpdateDiagnostics diagnostics(Operation::Update, dir.path());
        const auto args = diagnostics.powershellArguments(QDir::toNativeSeparators(script.fileName()),
            QDir::toNativeSeparators(dir.path()), QStringLiteral("5.0.0"), QStringLiteral("Debug"),
            QString(64, 'a'), QString(64, 'b'), QString(64, 'c'));
        QVERIFY(args.contains("-NoProfile"));
        QVERIFY(args.contains("-NonInteractive"));
        QVERIFY(args.contains("-Command"));
        QProcess process;
        process.setWorkingDirectory(dir.path());
        const QDir windowsRoot(qEnvironmentVariable("SystemRoot"));
        process.start(windowsRoot.filePath("System32/WindowsPowerShell/v1.0/powershell.exe"), args);
        QVERIFY2(process.waitForStarted(5000), qPrintable(process.errorString()));
        const auto pid = static_cast<quint32>(process.processId());
        QVERIFY(pid != 0);
        QElapsedTimer timer;
        timer.start();
        while (process.state() != QProcess::NotRunning && timer.elapsed() < 15000) {
            diagnostics.drain(pid);
            process.waitForFinished(20);
        }
        diagnostics.drain(pid);
        QCOMPARE(process.state(), QProcess::NotRunning);
        QCOMPARE(process.exitStatus(), QProcess::NormalExit);
        QCOMPARE(process.exitCode(), deferred ? 3010 : 1);
        diagnostics.finish(static_cast<unsigned long>(process.exitCode()));
        QCOMPARE(diagnostics.rebootRequired(), deferred);
        QCOMPARE(diagnostics.canRetry(), !deferred);
        if (deferred) {
            QCOMPARE(diagnostics.summary(), QStringLiteral("已登记在下次重启时替换登录组件"));
            QFile log(diagnostics.logPath());
            QVERIFY(log.open(QIODevice::ReadOnly));
            const auto text = QString::fromUtf8(log.readAll());
            QVERIFY(text.contains("warning inuse"));
            QVERIFY(text.contains("holders=LogonUI.exe (PID 2718) code=32"));
            QVERIFY(text.contains("success rebootRequired"));
            QVERIFY(text.contains("end exit=3010"));
            QVERIFY(!text.contains("未收到具体错误"));
        } else {
            QVERIFY(diagnostics.summary().contains("pipe fixture busy"));
            QVERIFY(diagnostics.summary().contains(Component));
            QVERIFY(diagnostics.summary().contains(Holder));
        }
    }
};

QTEST_MAIN(ServiceUpdateDiagnosticsTest)
#include "test_service_update_diagnostics.moc"
