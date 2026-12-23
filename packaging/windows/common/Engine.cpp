#include "Engine.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <windows.h>
#include <shellapi.h>

#include "BuildVersion.h"
#include "Deployment.h"
#include "Products.h"
#include "ProfileCleanup.h"
#include "installer/Setup.h"

namespace Native {
namespace {
#ifdef UD_UNINSTALL
constexpr bool removing = true;
#else
constexpr bool removing = false;
#endif

enum class Display { Full, Quiet, Passive };

struct Command {
    Display display = Display::Full;
    bool worker{}, shortcut = true;
    wstring path, expected, reportToken;
    HWND receiver{};

    void parse()
    {
        int argc{};
        auto args = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (!args) fail(L"无法读取命令行。", GetLastError());
        std::unique_ptr<void, decltype(&LocalFree)> close(args, LocalFree);
        bool valid = true;
        for (int i = 1; i < argc; ++i) {
            wstring_view arg(args[i]);
            if (InstallPath::same(arg, L"/quiet") || InstallPath::same(arg, L"/qn")
                || InstallPath::same(arg, L"/passive")) {
                if (display != Display::Full) valid = false;
                display = InstallPath::same(arg, L"/passive") ? Display::Passive : Display::Quiet;
            } else if (InstallPath::same(arg, L"/norestart")) {
                // The native installer never initiates an automatic restart.
            } else if (arg == L"--no-desktop") {
                shortcut = false;
            } else if (arg.starts_with(L"--worker=") && !worker) {
                expected = arg.substr(9);
                worker = true;
                if (!isHex(expected)) valid = false;
            } else if (arg.starts_with(L"--report=") && worker && !receiver) {
                const auto address = arg.substr(9);
                const auto separator = address.find(L',');
                if (separator == 0 || separator > 10 || address.find_first_not_of(L"0123456789") != separator
                    || !isHex(address.substr(separator + 1), 32)) {
                    valid = false;
                    continue;
                }
                const auto id = std::stoull(wstring(address.substr(0, separator)));
                if (!id || id > MAXDWORD) valid = false;
                receiver = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(id));
                reportToken = address.substr(separator + 1);
            } else if (!removing && path.empty() && InstallPath::same(arg.substr(0, 11), L"INSTALLDIR=")) {
                path = arg.substr(11);
                if (path.ends_with(L'\\')) path.pop_back();
                if (!InstallPath::validPath(path)) valid = false;
            } else valid = false;
        }
        if (!valid) fail(L"安装参数无效。", ERROR_INVALID_COMMAND_LINE);
    }
    wstring switches() const
    {
        if (display == Display::Quiet) return L" /qn";
        return display == Display::Passive ? L" /passive" : L"";
    }
};

bool elevated()
{
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    PSID group{};
    if (!AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
        0, 0, 0, 0, 0, 0, &group)) fail(L"无法检查管理员权限。", GetLastError());
    BOOL enabled{};
    const auto status = CheckTokenMembership(nullptr, group, &enabled);
    FreeSid(group);
    if (!status) fail(L"无法确认管理员权限。", GetLastError());
    return enabled != FALSE;
}

wstring imagePath()
{
    wchar_t path[32768]{};
    const auto size = GetModuleFileNameW(nullptr, path, 32768);
    if (!size || size >= 32768) fail(L"无法确定安装工具所在位置。", GetLastError());
    return path;
}

DWORD waitFor(HANDLE process)
{
    for (;;) {
        const auto result = MsgWaitForMultipleObjects(1, &process, FALSE, INFINITE, QS_ALLINPUT);
        if (result == WAIT_OBJECT_0) break;
        if (result != WAIT_OBJECT_0 + 1) fail(L"无法等待维护进程。", GetLastError());
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    DWORD code{};
    if (!GetExitCodeProcess(process, &code)) fail(L"无法获取维护结果。", GetLastError());
    return code;
}

DWORD launch(const wstring& exe, const wstring& args, bool elevate, bool wait,
             Window* receiver = nullptr, const wstring& token = {})
{
    const auto system = InstallPath::knownFolder(CSIDL_SYSTEM);
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    info.lpVerb = elevate ? L"runas" : L"open";
    info.lpFile = exe.c_str();
    info.lpDirectory = system.c_str();
    info.lpParameters = args.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info)) fail(L"无法启动维护程序或操作已取消。", GetLastError());
    Handle process(info.hProcess, CloseHandle);
    if (wait && !process) fail(L"无法获取维护进程。");
    if (!wait) return ERROR_SUCCESS;
    // ShellExecuteEx returns after the elevation prompt. Only accept display
    // data while waiting on the specific worker we started.
    const auto authorized = GetTickCount64();
    if (receiver) receiver->expectReport(GetProcessId(process.get()), token);
    const auto result = waitFor(process.get());
    if (receiver) {
        receiver->expectReport(0, {});
        if (!receiver->startTime())
            receiver->resume(authorized, L"无法接收管理员进程的操作明细。", false);
    }
    return result;
}

#ifndef UD_UNINSTALL
DWORD uninstallLegacy(const wstring& args)
{
    const auto system = InstallPath::knownFolder(CSIDL_SYSTEM);
    if (system.empty()) fail(L"无法定位系统卸载程序。");
    const auto exe = system + L"\\msiexec.exe";
    auto line = L"\"" + exe + L"\" " + args;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, system.c_str(), &startup, &pi))
        fail(L"无法启动旧版系统卸载程序。", GetLastError());
    CloseHandle(pi.hThread);
    Handle process(pi.hProcess, CloseHandle);
    return waitFor(process.get());
}
#endif

struct Plan {
    std::optional<Record> before;
    Products::Registration legacy;
    Page page{};
    wstring token;

    Plan(const Payload* package)
    {
        before = readRecord();
        if constexpr (!removing) {
            if (!before && package) legacy = Products::installed();
        }
        page = action(before, !legacy.product.empty(), package ? &package->manifest : nullptr);
        if (!legacy.product.empty() && version(legacy.release, 3) > version(package->manifest.release, 3))
            fail(L"已安装更高版本，无法降级。", ERROR_PRODUCT_VERSION);
        // Consent is for this exact product, not an installation which appeared
        // while the user was interacting with the dialog or the UAC prompt.
        wstring key = before ? before->path + before->id + sha(before->list)
                             : legacy.product + legacy.launcher + legacy.release;
        key += package ? sha(package->list) : L"uninstall";
        token = sha({reinterpret_cast<const BYTE*>(key.data()), key.size() * sizeof(wchar_t)});
    }
};

class MaintenanceLock {
    Handle mutex{CreateMutexW(nullptr, FALSE, L"Global\\UltraDesktop.NativeMaintenance.1"), CloseHandle};
public:
    MaintenanceLock()
    {
        const DWORD lock = mutex ? WaitForSingleObject(mutex.get(), 0) : WAIT_FAILED;
        if (lock != WAIT_OBJECT_0 && lock != WAIT_ABANDONED)
            fail(L"另一项安装维护正在运行。", ERROR_INSTALL_ALREADY_RUNNING);
    }
    ~MaintenanceLock() { ReleaseMutex(mutex.get()); }
};

struct Maintenance {
    HINSTANCE instance;
    Command command;
    std::unique_ptr<Window> ui;
    Handle logFile{nullptr, CloseHandle};
    wstring logPath;
    bool legacyRemoved = false;

    explicit Maintenance(HINSTANCE module) : instance(module) {}

    void log(const wstring& line) noexcept
    {
        try { if (ui) ui->detail(line); } catch (...) {}
        try { writeLog(line); } catch (...) {}
    }

    void writeLog(const wstring& line)
    {
        if (!logFile) {
            wchar_t temp[MAX_PATH]{};
            const auto n = GetTempPathW(MAX_PATH, temp);
            if (!n || n >= MAX_PATH) return;
            logPath = wstring(temp) + L"UltraDesktop-Setup-" + nonce() + L".log";
            auto file = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) { logPath.clear(); return; }
            logFile.reset(file);
        }
        DWORD count{};
        const auto text = line + L"\r\n";
        const auto size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (size <= 1) return;
        std::string utf8(size, 0);
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, utf8.data(), size, nullptr, nullptr);
        WriteFile(logFile.get(), utf8.data(), static_cast<DWORD>(size - 1), &count, nullptr);
    }

    DWORD execute(const Plan& approved, const Payload* package, const Selection& selected)
    {
        const Progress reporter{ui.get(), command.display == Display::Full, [this](const wstring& msg) { log(msg); }};
        reporter.show(L"正在核对安装目录…", 5);
        log(selected.path);
        MaintenanceLock lock;
        const Plan active(package);
        if (active.token != approved.token || (command.worker && active.token != command.expected))
            fail(L"安装状态已变化，请重新运行安装程序。");
        if (active.before && !InstallPath::same(active.before->path, selected.path))
            fail(L"升级和修复必须使用原安装目录。");
        const auto legacy = !active.legacy.product.empty();
        validateLocation(selected.path, bool(active.before) ||
                         (legacy && InstallPath::same(selected.path, active.legacy.directory())));
        const auto programs = InstallPath::knownFolder(CSIDL_PROGRAM_FILES);
        if (programs.empty()) fail(L"无法定位系统程序目录。");
        Workspace work(programs);
        if (package) {
            reporter.show(L"正在解压并校验安装文件…", 15);
            Cabinet(package->manifest, work.root()).extract(package->cabinet);
            log(L"已解压并校验 " + std::to_wstring(package->manifest.entries.size()) + L" 个文件");
        }
#ifndef UD_UNINSTALL
        if (legacy) {
            validateLocation(active.legacy.directory(), true);
            const auto previous = active.legacy.directory() + L"\\UltraDesktop.exe";
            reporter.check({previous, active.legacy.launcher});
            Products::checkBuild(previous, package->manifest.full);
            reporter.show(L"正在卸载旧版本，保留个人数据…", 32);
            Products::removePrevious(active.legacy, Products::installed, [this](const wstring& arguments) {
                log(L"正在等待 Windows Installer 卸载旧版本…");
                const auto code = uninstallLegacy(arguments);
                log(L"旧版卸载程序返回码 " + std::to_wstring(code));
                return code;
            });
            legacyRemoved = true;
            log(L"已确认旧版本卸载成功");
            validateLocation(selected.path, false);
        }
#endif
        Directories initial;
        std::optional<Record> next;
        if (package) {
            initial.parents(selected.path, true);
            const auto app = initial.hold(selected.path, Policy::Desktop, !active.before);
            if (!app) fail(L"无法核对已安装的程序目录。");
            next = Record{selected.path, fileId(app), {package->list.begin(), package->list.end()}, selected.shortcut};
        }
        Deployment deployment(active.before, next, work.root(), reporter);
        const auto result = deployment.execute();
        initial.close(true);
        if constexpr (removing) reporter.show(L"已移除程序，正在完成卸载…", 98);
        else reporter.show(active.page == Page::Repair ? L"修复完成" :
                           active.page == Page::Upgrade ? L"升级完成" : L"安装完成", 100);
        return result;
    }

    DWORD run()
    {
        command.parse();
        const auto system = InstallPath::knownFolder(CSIDL_SYSTEM);
        if (system.empty() || !SetCurrentDirectoryW(system.c_str()))
            fail(L"无法切换到系统工作目录。", GetLastError());
        const auto admin = elevated();
        if (command.worker && !admin) fail(L"此维护操作需要管理员权限。", ERROR_ELEVATION_REQUIRED);
        std::optional<Payload> package;
        if constexpr (!removing) {
            package = Payload::load(instance);
            constexpr char release[] = UD_RELEASE_VERSION_STR;
            constexpr char full[] = UD_FULL_VERSION_STR;
            if (package->manifest.release != wstring(release, release + sizeof(release) - 1)
                || package->manifest.full != wstring(full, full + sizeof(full) - 1))
                fail(L"安装程序与内嵌文件版本不一致。");
        }
        const Payload* data = package ? &*package : nullptr;
        const Plan plan(data);
        const auto image = imagePath();
        if constexpr (removing) {
            // The executable in the user-selected directory is only a link
            // to the verified machine copy. Exit it before touching any files.
            const auto protectedImage = InstallPath::serviceRoot() + L"\\uninstall.exe";
            const auto directory = pinFolder(InstallPath::serviceRoot(), Policy::Service);
            const auto engine = openFile(protectedImage);
            checkSecurity(engine.get(), protectedImage, Policy::Service);
            Manifest::parse(plan.before->list).find(false, L"uninstall.exe").verify(protectedImage);
            if (!InstallPath::same(image, protectedImage)) {
                if (command.worker || !InstallPath::same(image, plan.before->path + L"\\uninstall.exe"))
                    fail(L"卸载程序路径与安装记录不符。");
                if (command.display != Display::Full)
                    fail(L"静默卸载请直接调用受保护的卸载程序。\r\n" + protectedImage,
                         ERROR_INVALID_COMMAND_LINE);
                return launch(protectedImage, command.switches(), false, false);
            }
        }
        Selection selected;
        selected.path = plan.before ? plan.before->path :
            (!command.path.empty() ? command.path : (!plan.legacy.product.empty() ? plan.legacy.directory()
                                      : InstallPath::knownFolder(CSIDL_PROGRAM_FILES) + L"\\UltraDesktop"));
        selected.shortcut = plan.before && !command.worker ? plan.before->shortcut : command.shortcut;
        if (command.display != Display::Quiet) ui = std::make_unique<Window>(instance, plan.page);
        if (!command.worker && command.display == Display::Full) {
            if (!ui->choose(plan.page, selected)) return ERROR_INSTALL_USEREXIT;
        }
        DWORD result{};
        if (admin) {
            const auto work = [&] { return execute(plan, data, selected); };
            result = ui ? ui->perform(work) : work();
            if (command.worker && ui && command.receiver) {
                // Reporting is best effort and cannot change the outcome.
                try { ui->sendReport(command.receiver, command.reportToken); } catch (...) {}
            }
        } else {
            if (command.display != Display::Full) fail(L"静默安装或卸载需要管理员权限。", ERROR_ELEVATION_REQUIRED);
            auto args = L"--worker=" + plan.token;
            const auto token = nonce();
            args += L" --report=" + std::to_wstring(HandleToULong(ui->handle())) + L"," + token;
            if constexpr (!removing) {
                if (!InstallPath::validPath(selected.path)) fail(L"安装路径无效。");
                args += L" \"INSTALLDIR=" + selected.path + L"\"";
                if (!selected.shortcut) args += L" --no-desktop";
            }
            // Capture the original user's image-list slots before UAC. The
            // administrator can have a different Shell and different slots.
            ShellIconChanges<> userIcons;
            userIcons.prepare(selected.path, InstallPath::serviceRoot(), plan.before.has_value(), removing);
            ui->hide();
            result = launch(image, args, true, true, ui.get(), token);
            // A legacy MSI can also return 3010. In that case the worker
            // already explained why installation stopped before deployment.
            if (result == ERROR_SUCCESS_REBOOT_REQUIRED && plan.page == Page::Legacy) {
                const auto current = readRecord();
                if (!current || !InstallPath::same(current->path, selected.path) ||
                    sha(current->list) != sha(package->list)) return result;
            }
            if (result == ERROR_SUCCESS || result == ERROR_SUCCESS_REBOOT_REQUIRED) {
                // UAC may have used a different account. Create a local
                // transcript, never open a path supplied by another process.
                try { writeLog(ui->history()); } catch (...) {}
                if constexpr (!removing) {
                    try {
                        for (const auto id : {CSIDL_COMMON_PROGRAMS, CSIDL_COMMON_DESKTOPDIRECTORY}) {
                            if (id == CSIDL_COMMON_DESKTOPDIRECTORY && !selected.shortcut) continue;
                            userIcons.link(InstallPath::knownFolder(id), selected.path, ShortcutChange::Updated);
                        }
                    } catch (...) {} // Shell notifications cannot invalidate a committed install.
                }
                userIcons.publish();
            }
        }
        if (command.worker || (result != ERROR_SUCCESS && result != ERROR_SUCCESS_REBOOT_REQUIRED)) return result;
        if constexpr (removing) {
            // UAC can run the worker as another user. Clean only the
            // initiating account and never race a subsequent installation.
            const auto cleanup = [&]() -> DWORD {
                if (ui) ui->progress(L"正在完成卸载…", 99);
                log(selected.purge ? L"正在清理当前账户的个人数据…" : L"保留当前账户的个人数据");
                try {
                    MaintenanceLock lock;
                    if (!readRecord() && Profile::cleanup(selected.path, selected.purge)) return ERROR_SUCCESS;
                } catch (const Error& error) { log(error.message); }
                return ERROR_INSTALL_FAILURE;
            };
            const bool cleaned = (ui ? ui->perform(cleanup) : cleanup()) == ERROR_SUCCESS;
            log(L"卸载完成");
            if (ui) ui->progress(L"卸载完成", 100);
            if (!cleaned) {
                const wstring message = L"卸载已完成，部分个人文件或自启动项无法安全清理，已保留。";
                log(message);
                if (ui) ui->stopClock();
                if (command.display == Display::Full) MessageBoxW(nullptr, message.c_str(), L"卸载极域桌面", MB_ICONWARNING);
            }
        }
        if (command.display == Display::Full && ui->finish(removing, result != ERROR_SUCCESS, !admin, logPath)
            && !removing && !admin) {
            const auto current = readRecord();
            if (current && InstallPath::same(current->path, selected.path)) {
                const auto exe = selected.path + L"\\UltraDesktop.exe";
                Manifest::parse(current->list).find(false, L"UltraDesktop.exe").verify(exe);
                launch(exe, {}, false, false);
            }
        }
        return result;
    }

    int report(const Error& failure)
    {
        auto text = failure.message + L"\r\n错误码　" + std::to_wstring(failure.code);
        if (legacyRemoved) text += L"\r\n旧版已卸载，未自动恢复。个人数据已保留。";
        log(text);
        if (!logPath.empty()) text += L"\r\n日志　" + logPath;
        if (command.display == Display::Full && failure.code != ERROR_CANCELLED
            && failure.code != ERROR_INSTALL_USEREXIT) {
            if (ui && ui->handle() && ui->startTime() && IsWindowVisible(ui->handle()))
                ui->failure(logPath);
            else MessageBoxW(nullptr, text.c_str(), removing ? L"卸载极域桌面" : L"安装极域桌面",
                             MB_OK | MB_ICONWARNING);
        }
        return static_cast<int>(failure.code);
    }
};
} // namespace

int mainWindow(HINSTANCE instance)
{
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(init)) return ERROR_INSTALL_FAILURE;
    int code{};
    try {
        Maintenance operation(instance);
        try { code = static_cast<int>(operation.run()); }
        catch (const Error& error) { code = operation.report(error); }
        catch (...) { code = operation.report({ERROR_INSTALL_FAILURE, L"安装维护发生异常，请检查操作日志。"}); }
    } catch (...) { code = ERROR_INSTALL_FAILURE; }
    CoUninitialize();
    return code;
}
} // namespace Native
