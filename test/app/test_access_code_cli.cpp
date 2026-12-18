#include <windows.h>
#include <sddl.h>

#include <QtCore/QByteArrayList>
#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QProcess>
#include <QtCore/QScopeGuard>
#include <QtCore/QStandardPaths>
#include <QtCore/QTemporaryDir>
#include <QtTest/QTest>

#include "BuildVersion.h"
#include "common/config/LocalAccessCode.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/config/SettingsManager.h"
#include "common/crypto/PasswordCrypto.h"

namespace {
const auto program = QStringLiteral(ACCESS_CODE_CLI_FIXTURE);
const auto query = QStringLiteral("--show-access-code");
const auto consoleValue = QStringLiteral("testcode2345");

bool put(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush();
}

// 输出与期望值只在内存中比较，任何失败都不能让 QtTest 打印原值。
QByteArray snapshot(const QDir& dir)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const auto& info : dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden)) {
        hash.addData(info.fileName().toUtf8());
        hash.addData(QByteArray::number(info.lastModified().toMSecsSinceEpoch()));
        QFile file(info.filePath());
        if (file.open(QIODevice::ReadOnly)) hash.addData(file.readAll());
    }
    return hash.result();
}

// 在单独的隐藏控制台中启动替身，不传标准句柄，验证输出写入父控制台。
int runInConsole(const QString& option)
{
    const auto output = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (output == INVALID_HANDLE_VALUE) return 91;
    const auto closeOutput = qScopeGuard([&] { CloseHandle(output); });
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (!GetConsoleScreenBufferInfo(output, &info)) return 92;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    auto command = ('"' + QDir::toNativeSeparators(program) + "\" " + option).toStdWString();
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &child))
        return 93;
    const auto closeChild = qScopeGuard([&] { CloseHandle(child.hThread); CloseHandle(child.hProcess); });
    DWORD code = 1;
    if (WaitForSingleObject(child.hProcess, 5000) != WAIT_OBJECT_0
        || !GetExitCodeProcess(child.hProcess, &code) || code != 0) return 94;
    if (option.startsWith("--connect ")) return 0;
    if (option == "--service-status") {
        // 读取隐藏父终端的屏幕缓冲，不把内容复制到测试日志。
        QString report;
        for (SHORT offset = 0; offset < 12; ++offset) {
            wchar_t row[256]{};
            DWORD count{};
            const COORD start{0, static_cast<SHORT>(info.dwCursorPosition.Y + offset)};
            const auto length = qMin<DWORD>(info.dwSize.X, 256);
            if (!ReadConsoleOutputCharacterW(output, row, length, start, &count)) return 95;
            report += QString::fromWCharArray(row, count).trimmed();
        }
        return report.contains(UD_RELEASE_VERSION_STR) && report.contains(UD_FULL_VERSION_STR)
            && report.contains("5.1.2.304") && report.contains("5.0.1")
            && report.endsWith("6157") && !report.contains("识别码同步状态") && !report.contains("Access code sync status")
            && !report.contains(consoleValue) ? 0 : 96;
    }
    wchar_t line[64]{};
    DWORD count = 0;
    if (!ReadConsoleOutputCharacterW(output, line, static_cast<DWORD>(consoleValue.size()),
                                     info.dwCursorPosition, &count)) return 95;
    return QString::fromWCharArray(line, count) == consoleValue ? 0 : 96;
}
} // namespace

class AccessCodeCliTest : public QObject {
    Q_OBJECT
private:
    static void check(const QDir& dir, int status, const QByteArray& expected = {},
                      const QStringList& arguments = {query}, bool console = false)
    {
        const auto before = snapshot(dir);
        QProcess process;
        process.setWorkingDirectory(dir.path());
        if (console) {
            process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
                args->flags = (args->flags & ~DWORD(CREATE_NO_WINDOW)) | CREATE_NEW_CONSOLE;
                // 让隐藏父进程的默认句柄指向新控制台。否则子进程会沿用
                // QProcess 创建的管道，把输出写回测试进程而非 CONOUT$。
                args->startupInfo->dwFlags &= ~DWORD(STARTF_USESTDHANDLES);
                args->startupInfo->dwFlags |= STARTF_USESHOWWINDOW;
                args->startupInfo->wShowWindow = SW_HIDE;
            });
            process.start(QCoreApplication::applicationFilePath(), QStringList{"--hidden-console"} + arguments);
        } else {
            process.start(program, arguments);
        }
        QVERIFY(process.waitForFinished(10000));
        QCOMPARE(process.exitStatus(), QProcess::NormalExit);
        QCOMPARE(process.exitCode(), status);
        const auto out = process.readAllStandardOutput();
        const auto err = process.readAllStandardError();
        if (status) {
            QVERIFY(out.isEmpty());
            QVERIFY(!err.trimmed().isEmpty());
        } else {
            QVERIFY(err.isEmpty());
            const bool matches = arguments.contains("--help")
                ? out.contains("--show-access-code") && out.contains("--connect") && out.contains("--service-status")
                    && !out.contains("识别码同步状态") && !out.toLower().contains("access code sync status")
                : out == expected;
            QVERIFY(matches);
        }
        QVERIFY(before == snapshot(dir));
    }

private slots:
#ifndef QT_DEBUG
    void guiLaunchReleasesConsole()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QVERIFY(put(tmp.filePath("cli-test.marker"), {}));
        const auto name = QStringLiteral("Local\\UltraDesktop GUI test %1").arg(GetCurrentProcessId());
        const auto event = CreateEventW(nullptr, TRUE, FALSE, name.toStdWString().c_str());
        QVERIFY(event);
        const auto closeEvent = qScopeGuard([&] { CloseHandle(event); });
        check(QDir(tmp.path()), 0, {}, {"--connect", name}, true);
        QCOMPARE(WaitForSingleObject(event, 5000), DWORD(WAIT_OBJECT_0));
    }
#endif

    void terminalUsesConsoleSubsystem()
    {
        // QProcess 会等 GUI 程序退出，无法复现交互式 PowerShell 提前显示提示符的问题。
        // 检查实际生成的替身，确保 Debug 和 Release 都让终端同步等待。
        QFile image(program);
        QVERIFY(image.open(QIODevice::ReadOnly));
        IMAGE_DOS_HEADER dos{};
        QCOMPARE(image.read(reinterpret_cast<char*>(&dos), sizeof(dos)), qint64(sizeof(dos)));
        QVERIFY(dos.e_magic == IMAGE_DOS_SIGNATURE && image.seek(dos.e_lfanew));
        IMAGE_NT_HEADERS nt{};
        QCOMPARE(image.read(reinterpret_cast<char*>(&nt), sizeof(nt)), qint64(sizeof(nt)));
        QVERIFY(nt.Signature == IMAGE_NT_SIGNATURE);
        QVERIFY(nt.OptionalHeader.Subsystem == IMAGE_SUBSYSTEM_WINDOWS_CUI);
    }

    void helpAndVersion()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QVERIFY(put(tmp.filePath("cli-test.marker"), {}));
        QVERIFY(put(tmp.filePath("fixture.json"), "{broken"));
        const QDir dir(tmp.path());
        check(dir, 0, {}, {"--help"});
        const auto expected = QByteArrayLiteral("UltraDesktop " UD_RELEASE_VERSION_STR " (internal " UD_FULL_VERSION_STR ")\n");
        check(dir, 0, expected, {"--version"});
        check(dir, 0, expected, {"-v"});
    }

    void serviceStatus_data()
    {
        QTest::addColumn<int>("status");
        QTest::addColumn<QByteArray>("version");
        const auto add = [](const char* name, int status, const char* version = "") {
            QTest::newRow(name) << status << QByteArray(version);
        };
        add("missing", 8);
        add("denied", 4);
        add("unavailable", 10);
        add("stopped", 8);
        add("paused", 8);
        add("starting", 10);
        add("no-pid", 10);
        add("match", 0, "5.0.1");
        add("different", 9, "5.0.1");
        add("file-denied", 0, "5.0.1");
        add("not-listening", 0, "5.0.1");
        add("disabled", 10, "5.0.1");
        add("corrupt", 10, "5.0.1");
        add("forbidden", 4, "5.0.1");
        add("busy", 10, "5.0.1");
        add("not-configured", 10, "5.0.1");
        add("no-record", 10, "5.0.1");
        add("bad-record", 10, "5.0.1");
        add("old", 10);
        add("health", 10, "4.3.2");
        add("timeout", 10);
        add("identity", 10, "4.3.2");
        add("pipe-denied", 4, "4.3.2");
        add("malformed", 10, "4.3.2");
    }

    void serviceStatus()
    {
        QFETCH(int, status);
        QFETCH(QByteArray, version);
        const QByteArray name = QTest::currentDataTag();
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QVERIFY(put(tmp.filePath("cli-test.marker"), {}));
        QVERIFY(put(tmp.filePath("service.test"), name));
        const auto encrypted = PasswordCrypto::seal(LocalAccessCode::Purpose, 'P' + consoleValue).toLatin1();
        QVERIFY(!encrypted.isEmpty());
        QVERIFY(put(tmp.filePath("fixture.bin"), encrypted));
        QByteArray config = R"({"Server":{"listenPort":5921},"ConnectionHistory":[{"password":"NeverDisplayHistory"}]})";
        if (name == "corrupt") config = "{broken";
        if (name == "disabled") config = R"({"Server":{"passwordEnabled":false}})";
        QVERIFY(put(tmp.filePath("fixture.json"), config));
        const QDir dir(tmp.path());
        const auto before = snapshot(dir);
        if (name == "match") check(dir, 0, {}, {"--service-status"}, true);
        QProcess process;
        process.setWorkingDirectory(dir.path());
        process.start(program, {"--service-status"});
        QVERIFY(process.waitForFinished(10000));
        QCOMPARE(process.exitStatus(), QProcess::NormalExit);
        QCOMPARE(process.exitCode(), status);
        const auto out = process.readAllStandardOutput();
        QVERIFY(process.readAllStandardError().isEmpty());
        QVERIFY(before == snapshot(dir));
        QVERIFY(!out.contains(consoleValue.toUtf8()) && !out.contains(encrypted) && !out.contains("NeverDisplayHistory"));
        const bool installed = name != "missing" && name != "denied" && name != "unavailable";
        const bool fileKnown = installed && name != "old" && name != "file-denied";
        const bool listening = version == "5.0.1" && name != "not-listening" && name != "forbidden"
            && name != "busy" && name != "not-configured";
        const bool running = installed && name != "stopped" && name != "paused" && name != "starting" && name != "no-pid";
        const bool hasPortLine = listening || name == "not-listening";
        const auto lines = out.trimmed().split('\n');
        QCOMPARE(lines.size(), 3 + installed + running + hasPortLine);
        QVERIFY(lines.at(0).endsWith(UD_RELEASE_VERSION_STR));
        QVERIFY(lines.at(1).endsWith(UD_FULL_VERSION_STR));
        // 构建序号可能与端口相同。只在服务报告中核对文件、IPC 和监听状态。
        const auto service = lines.sliced(2).join('\n');
        QVERIFY(!service.contains("5921"));
        QCOMPARE(service.contains("6157"), listening);
        QCOMPARE(service.contains("5.1.2"), fileKnown);
        if (fileKnown) QVERIFY(lines.at(3).endsWith(name == "match" ? "5.1.2.304" : "5.1.2"));
        for (const auto* value : {"4.3.2", "5.0.1"})
            QCOMPARE(service.contains(value), version == value);
        if (!version.isEmpty()) QVERIFY(lines.at(4).endsWith(version));
        QVERIFY(!out.contains("识别码同步状态") && !out.contains("Access code sync status"));
        QVERIFY(!out.contains("已同步") && !out.contains("In sync") && !out.contains("不一致") && !out.contains("Mismatch"));
        QVERIFY(!out.contains("无法核验") && !out.contains("Unable to verify"));
        QVERIFY(!out.contains("请在已解锁的本机桌面") && !out.contains("Use an approved application"));
    }

    void mutuallyExclusiveQueries()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QVERIFY(put(tmp.filePath("cli-test.marker"), {}));
        const QDir dir(tmp.path());
        check(dir, 1, {}, {"--service-status", query});
        check(dir, 1, {}, {query, "--service-status"});
        check(dir, 1, {}, {"--service-status", "--connect", "localhost"});
        check(dir, 1, {}, {"--service-status=local"});
        check(dir, 1, {}, {"--service-status", "--service-status"});
    }

    void matchesGui()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QVERIFY(put(tmp.filePath("cli-test.marker"), {}));
        const QDir dir(tmp.path());
        SettingsManager settings(tmp.filePath("fixture.json"));
        QVERIFY(settings.load());
        QVERIFY(settings.initializeAccessCode());
        QVERIFY(settings.accessCodePending());
        const auto pending = RemoteAccessSettings::load(settings);
        QVERIFY(pending.has_value());
        check(dir, 0, pending->toUtf8() + '\n');
        QVERIFY(settings.accessCodePending());
        QVERIFY(settings.confirmAccessCode(*pending));
        QVERIFY(settings.load());
        QVERIFY(settings.initializeAccessCode());
        QVERIFY(!settings.accessCodePending());
        const auto current = RemoteAccessSettings::load(settings);
        QVERIFY(current && current == pending);
        check(dir, 0, current->toUtf8() + '\n');
        check(dir, 1, {}, {query, "--connect", "host"});
        check(dir, 1, {}, {"--unknown", query});
        check(dir, 1, {}, {query, query});
        check(dir, 1, {}, {query + "=ignored"});
        const auto encrypted = PasswordCrypto::seal(LocalAccessCode::Purpose, 'A' + consoleValue).toLatin1();
        QVERIFY(!encrypted.isEmpty());
        QVERIFY(put(tmp.filePath("fixture.bin"), encrypted));
        check(dir, 0, {}, {query}, true);
    }

    void readOnlyLookup_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<int>("status");
        const auto add = [](const char* name, int status) {
            QTest::newRow(name) << QString::fromLatin1(name) << status;
        };
        add("only-user-record", 0);
        add("user-record-first", 0);
        add("migrating", 0);
        add("recovering", 0);
        add("empty", 2);
        add("legacy-enabled", 2);
        add("history-only", 2);
        add("legacy-disabled", 3);
        add("permission-denied", 4);
        add("invalid-config", 5);
        add("lost-record", 5);
        add("broken-record", 6);
        add("wrong-purpose", 6);
        add("short", 6);
        add("long", 6);
        add("uppercase", 6);
        add("invalid-json-code", 6);
        add("bad-migration-proof", 6);
        add("newline", 6);
        add("escape", 6);
    }

    void readOnlyLookup()
    {
        QFETCH(QString, name);
        QFETCH(int, status);
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QVERIFY(put(tmp.filePath("cli-test.marker"), {}));
        const auto config = tmp.filePath("fixture.json");
        const auto record = tmp.filePath("fixture.bin");
        QString code = RemoteAccessSettings::generate();
        if (name == "short") code.chop(1);
        if (name == "long") code += 'x';
        if (name == "uppercase") code = code.toUpper();
        if (name == "invalid-json-code") code = QStringLiteral("abcd2345efgl");
        if (name == "newline") code.back() = '\n';
        if (name == "escape") code.back() = QChar(27);
        auto plain = 'A' + code;
        if (name == "migrating" || name == "bad-migration-proof")
            plain = 'M' + code + QString(64, name == "migrating" ? 'a' : 'g');
        if (name == "recovering") plain = 'R' + code;
        const auto local = PasswordCrypto::seal(LocalAccessCode::Purpose, plain);
        const auto remote = PasswordCrypto::seal("UltraDesktop/history/v1/other/5921",
                                                  'A' + RemoteAccessSettings::generate());
        QVERIFY(!local.isEmpty() && !remote.isEmpty());
        QJsonObject server;
        if (name == "legacy-enabled" || name == "legacy-disabled") {
            server["passwordEnabled"] = name == "legacy-enabled";
            server["username"] = "fixture";
            server["password"] = PasswordCrypto::encrypt("fixture", code);
        }
        if (name == "lost-record") server["accessCodeInitialized"] = true;
        if (name == "invalid-json-code") server["accessCode"] = local;
        if (name == "permission-denied" || name == "user-record-first" || name == "broken-record")
            server["accessCode"] = PasswordCrypto::seal(LocalAccessCode::Purpose, 'A' + RemoteAccessSettings::generate());
        const QJsonArray history{QJsonObject{{"host", "other"}, {"accessCode", remote}, {"rememberAccessCode", true}},
                                 QJsonObject{{"host", "legacy"}, {"password", "invalid"}, {"username", "fixture"}}};
        const QJsonObject data{{"Server", server}, {"ConnectionHistory", history}};
        if (name == "invalid-config") {
            QVERIFY(put(config, "{broken"));
        } else if (name != "empty" && name != "only-user-record") {
            QVERIFY(put(config, QJsonDocument(data).toJson()));
        }
        if (name == "wrong-purpose") {
            QVERIFY(put(record, remote.toLatin1()));
        } else if (name == "broken-record") {
            QVERIFY(put(record, "not-base64!"));
        } else if (status == 0 || status == 3 || status == 4 || name == "invalid-config"
                   || (status == 6 && name != "invalid-json-code")) {
            QVERIFY(put(record, local.toLatin1()));
        }
        if (name == "permission-denied") {
            // 只对本例临时文件拒绝 FILE_READ_DATA，仍保留所有者删除权限。
            PSECURITY_DESCRIPTOR descriptor = nullptr;
            QVERIFY(ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(D;;0x1;;;WD)(A;;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr));
            const auto release = qScopeGuard([&] { LocalFree(descriptor); });
            QVERIFY(SetFileSecurityW(QDir::toNativeSeparators(record).toStdWString().c_str(),
                                     DACL_SECURITY_INFORMATION, descriptor));
            QFile denied(record);
            QVERIFY(!denied.open(QIODevice::ReadOnly));
        }
        check(QDir(tmp.path()), status, code.toUtf8() + '\n');
    }
};

int main(int argc, char* argv[])
{
    QStandardPaths::setTestModeEnabled(true);
    if (argc >= 3 && QByteArray(argv[1]) == "--hidden-console") {
        if (argc == 4 && QByteArray(argv[2]) == "--connect")
            return runInConsole(QStringLiteral("--connect \"%1\"").arg(QString::fromLocal8Bit(argv[3])));
        if (argc == 3 && (QByteArray(argv[2]) == "--service-status" || QByteArray(argv[2]) == "--show-access-code"))
            return runInConsole(QString::fromLatin1(argv[2]));
        return 98;
    }
    QCoreApplication app(argc, argv);
    AccessCodeCliTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_access_code_cli.moc"
