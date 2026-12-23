#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <windows.h>
#include <commctrl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "common/Window.h"

namespace {
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using Native::Page;

enum : int { Label = 101, Path, Browse, Hint, Option, Meter, Percent, Rule,
             DetailsToggle, DetailsText, CopyAll, Elapsed, OpenLog };
enum : UINT_PTR { PageTimer = 0x5c01, SlowTimer, FrozenTimer };
constexpr auto sampleLog = LR"(C:\Temp\UltraDesktop-Setup-preview.log)";
thread_local std::wstring copied;

std::wstring textOf(HWND control)
{
    std::wstring result(static_cast<size_t>(GetWindowTextLengthW(control)) + 1, L'\0');
    const int size = GetWindowTextW(control, result.data(), static_cast<int>(result.size()));
    result.resize(static_cast<size_t>(size));
    return result;
}

bool visible(HWND hwnd, int id)
{
    return IsWindowVisible(GetDlgItem(hwnd, id)) != FALSE;
}

bool click(HWND hwnd, int id)
{
    const auto button = GetDlgItem(hwnd, id);
    if (!IsWindowVisible(button) || !IsWindowEnabled(button)) return false;
    SendMessageW(button, BM_CLICK, 0, 0);
    return true;
}

int seconds(HWND hwnd)
{
    const auto text = textOf(GetDlgItem(hwnd, Elapsed));
    if (!text.starts_with(L"总用时") || text.size() < 8) return -1;
    const auto digits = text.substr(text.size() - 8);
    if (digits[2] != L':' || digits[5] != L':') return -1;
    int result = 0;
    for (const auto i : {0, 3, 6}) {
        const auto pair = digits.substr(i, 2);
        if (pair.find_first_not_of(L"0123456789") != pair.npos) return -1;
        const int value = (pair[0] - L'0') * 10 + (pair[1] - L'0');
        if (i && value >= 60) return -1;
        result = result * 60 + value;
    }
    return result;
}

bool snapshot(HWND hwnd, int width, int height, const fs::path& file)
{
    const auto dc = GetDC(hwnd);
    const auto bitmap = CreateCompatibleBitmap(dc, width, height);
    const auto buffer = CreateCompatibleDC(dc);
    ReleaseDC(hwnd, dc);
    const auto previous = SelectObject(buffer, bitmap);
    const bool rendered = PrintWindow(hwnd, buffer, 0) != FALSE;
    SelectObject(buffer, previous);
    DeleteDC(buffer);

    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICBitmap> image;
    const bool ready = rendered && SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
        CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))
        && SUCCEEDED(factory->CreateBitmapFromHBITMAP(bitmap, nullptr, WICBitmapIgnoreAlpha, &image));
    DeleteObject(bitmap);
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    return ready && SUCCEEDED(factory->CreateStream(&stream))
        && SUCCEEDED(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE))
        && SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))
        && SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))
        && SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr))
        && SUCCEEDED(frame->WriteSource(image.Get(), nullptr))
        && SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

struct Step {
    const char* name;
    bool checked{};
    bool cancel{};
    bool toggle{};
    bool repeat{};
};

struct Preview {
    fs::path output;
    std::ofstream layout;
    Step step{};
    bool passed{};
    std::wstring expected;
    int idleStart = -1, frozen = -1;
    HANDLE resume{};

    void append(Native::Window& window, const std::wstring& line)
    {
        window.detail(line);
        if (!expected.empty()) expected += L"\r\n";
        expected += line;
    }

    bool details(HWND hwnd) const
    {
        const auto box = GetDlgItem(hwnd, DetailsText);
        const auto style = GetWindowLongPtrW(box, GWL_STYLE);
        if (!(style & ES_MULTILINE) || !(style & ES_READONLY) || expected.empty()
            || textOf(box) != expected) return false;
        // The test executable always installs its own copy sink before the
        // first interaction. Neither OpenLog nor the real clipboard is used.
        copied.clear();
        return click(hwnd, CopyAll) && copied == expected;
    }

    bool inspect(HWND hwnd, const char* page, int progress = -1, bool expanded = false, bool log = false)
    {
        RECT outer{}, client{};
        if (!IsWindowVisible(hwnd) || !GetWindowRect(hwnd, &outer) || !GetClientRect(hwnd, &client)
            || !SendMessageW(hwnd, WM_GETICON, ICON_SMALL, 0)) return false;
        unsigned count = 0;
        EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM arg) -> BOOL {
            if (IsWindowVisible(window)) ++*reinterpret_cast<unsigned*>(arg);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&count));
        if (count != 1) return false;
        const int width = outer.right - outer.left, height = outer.bottom - outer.top;
        const bool record = !output.empty() && !step.repeat;
        if (record) {
            if (!snapshot(hwnd, width, height, output / (std::string(page) + ".png"))) return false;
            layout << (layout.tellp() > std::streampos(1) ? ",\n" : "") << "{\"Name\":\"" << page
                   << "\",\"Width\":" << width << ",\"Height\":" << height << ",\"Controls\":[";
        }
        std::vector<RECT> bounds;
        HWND field{}, browse{}, option{}, meter{};
        bool legacyHint = false;
        for (auto child = GetWindow(hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
            if (!IsWindowVisible(child)) continue;
            RECT box{};
            GetWindowRect(child, &box);
            MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&box), 2);
            if (IsRectEmpty(&box) || box.top < 0 || box.left < 0
                || box.right > client.right || box.bottom > client.bottom) return false;
            for (auto& other : bounds) {
                RECT overlap{};
                if (IntersectRect(&overlap, &box, &other)) return false;
            }
            wchar_t type[64]{}, text[256]{};
            GetClassNameW(child, type, 64);
            GetWindowTextW(child, text, 256);
            const auto style = GetWindowLongPtrW(child, GWL_STYLE);
            if (!_wcsicmp(type, L"Edit") && GetDlgCtrlID(child) == Path) field = child;
            if (!_wcsicmp(type, PROGRESS_CLASSW)) meter = child;
            if (!_wcsicmp(type, L"Button")) {
                if ((style & BS_TYPEMASK) == BS_AUTOCHECKBOX) option = child;
                else if (GetDlgCtrlID(child) == Browse) browse = child;
            }
            if (std::wstring_view(text) == L"检测到旧版本，安装时将自动卸载并保留个人数据。") legacyHint = true;
            if (record) {
                layout << (bounds.empty() ? "" : ",") << "{\"Id\":" << GetDlgCtrlID(child)
                       << ",\"X\":" << box.left << ",\"Y\":" << box.top
                       << ",\"Width\":" << box.right - box.left << ",\"Height\":" << box.bottom - box.top << "}";
            }
            bounds.push_back(box);
        }
        if (record) layout << "]}";
        const std::string_view name(page);
        if (legacyHint != (name == "Legacy")) return false;
        const bool editable = name == "Install" || name == "Legacy";
        const bool hasPath = editable || name == "Upgrade" || name == "Repair";
        const bool options = hasPath || name == "Uninstall";
        if (hasPath != bool(field) || editable != bool(browse)) return false;
        if (field && bool(GetWindowLongPtrW(field, GWL_STYLE) & ES_READONLY) == editable) return false;
        if (visible(hwnd, DetailsToggle) == options || visible(hwnd, Elapsed) == options
            || visible(hwnd, DetailsText) != expanded || visible(hwnd, CopyAll) != expanded
            || visible(hwnd, OpenLog) != log || visible(hwnd, IDCANCEL) != options) return false;
        if (!options && seconds(hwnd) < 0) return false;
        if (expanded && !details(hwnd)) return false;
        if (progress >= 0) return meter && SendMessageW(meter, PBM_GETPOS, 0, 0) == progress
            && !visible(hwnd, IDOK) && !option;
        if (!visible(hwnd, IDOK) || meter) return false;
        if (bool(option) != (options || name.starts_with("Finish"))) return false;
        if (option && (SendMessageW(option, BM_GETCHECK, 0, 0) == BST_CHECKED) != step.checked) return false;
        if (option && step.toggle && !click(hwnd, Option)) return false;
        return true;
    }

    bool modalPage(HWND hwnd)
    {
        const std::string_view name(step.name);
        const bool done = name == "Finish" || name == "UninstalledExpanded";
        const bool failed = name.ends_with("Failure");
        // The installer finishes collapsed. The uninstaller finishes while
        // expanded. Both failures must open details without a button click.
        if (!inspect(hwnd, step.name, -1, failed || name == "UninstalledExpanded", done || failed)) return false;
        if (name == "Finish") {
            if (!click(hwnd, DetailsToggle) || !inspect(hwnd, "FinishExpanded", -1, true, true)
                || !click(hwnd, DetailsToggle)) return false;
        }
        if (name == "UninstalledExpanded") {
            if (!click(hwnd, DetailsToggle) || !inspect(hwnd, "Uninstalled", -1, false, true)) return false;
        }
        return true;
    }

    // Do not let the simulated worker finish until the UI has processed
    // input and advanced its own timer without receiving progress updates.
    static void CALLBACK idle(HWND hwnd, UINT, UINT_PTR id, DWORD)
    {
        const auto self = reinterpret_cast<Preview*>(GetPropW(hwnd, L"UD.TestWindow"));
        if (!self || !self->resume) return;
        try {
            if (textOf(GetDlgItem(hwnd, Label)) != L"正在复制程序文件…") return;
            if (self->idleStart < 0) {
                const int now = seconds(hwnd);
                if (now >= 0 && click(hwnd, DetailsToggle)
                    && self->inspect(hwnd, "ProgressExpanded", 64, true)) {
                    self->idleStart = now;
                    return;
                }
            } else {
                const auto now = seconds(hwnd);
                if (now == self->idleStart) return;
                self->passed = now > self->idleStart && click(hwnd, DetailsToggle)
                    && !visible(hwnd, DetailsText) && !visible(hwnd, CopyAll);
            }
        } catch (...) { self->passed = false; }
        KillTimer(hwnd, id);
        SetEvent(self->resume);
    }

    static void CALLBACK drive(HWND hwnd, UINT, UINT_PTR id, DWORD)
    {
        KillTimer(hwnd, id);
        auto self = reinterpret_cast<Preview*>(GetPropW(hwnd, L"UD.TestWindow"));
        if (self) {
            try {
                if (id == FrozenTimer) {
                    self->passed = self->frozen >= 0 && self->frozen == seconds(hwnd);
                } else {
                    self->passed = self->modalPage(hwnd);
                    const std::string_view name(self->step.name);
                    if (self->passed && (name == "Finish" || name == "Failure")) {
                        self->frozen = seconds(hwnd);
                        if (SetTimer(hwnd, FrozenTimer, 1250, drive)) return;
                        self->passed = false;
                    }
                }
            }
            catch (...) { self->passed = false; }
        }
        SendMessageW(hwnd, WM_COMMAND, self && self->passed && !self->step.cancel ? IDOK : IDCANCEL, 0);
    }

    bool schedule(HWND hwnd, Step input)
    {
        step = input;
        passed = false;
        return SetTimer(hwnd, PageTimer, 60, drive) != 0;
    }

    bool installing(Native::Window& window)
    {
        const auto hwnd = window.handle();
        step = {"Progress"};
        const auto tick = GetTickCount64();
        window.begin(tick > 65000 ? tick - 65000 : tick);
        window.progress(L"正在解压安装文件…", 38);
        append(window, L"已检查主程序安装目录");
        append(window, L"已解压并校验安装文件");
        append(window, L"已卸载旧版本，保留个人数据");
        append(window, L"正在安装极域桌面");
        SendMessageW(hwnd, WM_CLOSE, 0, 0);
        if (!inspect(hwnd, step.name, 38) || (tick > 65000 && seconds(hwnd) < 65)) return false;

        std::unique_ptr<void, decltype(&CloseHandle)> ready(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
        if (!ready || !SetTimer(hwnd, SlowTimer, 80, idle)) return false;
        resume = ready.get();
        passed = false;
        const auto ui = GetCurrentThreadId();
        constexpr auto line = L"正在复制 UltraDesktop.exe";
        expected += L"\r\n";
        expected += line;
        const auto code = window.perform([&]() -> DWORD {
            if (GetCurrentThreadId() == ui) return ERROR_INVALID_THREAD_ID;
            window.detail(line);
            window.progress(L"正在复制程序文件…", 64);
            return WaitForSingleObject(ready.get(), 6000) == WAIT_OBJECT_0 ? 73 : ERROR_TIMEOUT;
        });
        KillTimer(hwnd, SlowTimer);
        resume = nullptr;
        if (code != 73 || !passed || window.detailsVisible() || window.history() != expected) return false;
        append(window, L"已安装并启动无人值守服务");
        append(window, L"安装完成");
        window.progress(L"安装完成", 100);
        return true;
    }

    bool scrolling(Native::Window& window)
    {
        const auto hwnd = window.handle();
        if (window.startTime() || !window.history().empty() || window.detailsVisible()) return false;
        expected.clear();
        window.progress(L"正在验证文件…", 35);
        if (!window.startTime() || !click(hwnd, DetailsToggle)) return false;
        const auto edit = GetDlgItem(hwnd, DetailsText);
        for (int i = 1; i <= 80; ++i) append(window, L"已验证文件 " + std::to_wstring(i));
        SCROLLINFO info{};
        info.cbSize = sizeof(info);
        info.fMask = SIF_ALL;
        if (!GetScrollInfo(edit, SB_VERT, &info) || !info.nPage || info.nPos <= 0
            || info.nPos + static_cast<int>(info.nPage) <= info.nMax || !details(hwnd)) {
            std::fprintf(stderr, "Details scroll position %d page %u maximum %d\n",
                         info.nPos, info.nPage, info.nMax);
            return false;
        }
        SendMessageW(edit, EM_SETSEL, 2, 5);
        SendMessageW(edit, WM_VSCROLL, SB_TOP, 0);
        const auto first = SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0);
        append(window, L"正在核验最后一个文件");
        DWORD left{}, right{};
        SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&left), reinterpret_cast<LPARAM>(&right));
        const auto after = SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0);
        if (left != 2 || right != 5 || first || after != first) {
            std::fprintf(stderr, "Selection %lu..%lu, top line %lld -> %lld\n", left, right,
                         static_cast<long long>(first), static_cast<long long>(after));
            return false;
        }
        return details(hwnd);
    }

    bool failedOperation(Native::Window& window, bool remove)
    {
        if (!window.history().empty() || window.detailsVisible()) return false;
        expected.clear();
        const auto tick = GetTickCount64();
        window.begin(tick > 9000 ? tick - 9000 : tick);
        window.progress(L"正在核验系统服务…", 42);
        append(window, remove ? L"已核对卸载记录" : L"已检查主程序安装目录");
        append(window, L"正在核验系统服务和登录组件");
        append(window, L"无法查询无人值守服务状态。");
        append(window, L"错误码　5");
        append(window, L"已回滚本次更改。");
        if (!schedule(window.handle(), {remove ? "UninstallFailure" : "Failure"})) return false;
        window.failure(sampleLog);
        return passed;
    }

    bool transferReport(const Native::Window& sender) const
    {
        // Both windows are local, hidden, and on our private test desktop.
        Native::Window receiver(GetModuleHandleW(nullptr), Page::Uninstall);
        const auto target = receiver.handle();
        if (!target || IsWindowVisible(target) || IsWindowVisible(sender.handle())) return false;
        const std::wstring token(32, L'a');
        receiver.expectReport(GetCurrentProcessId(), token);
        if (sender.sendReport(target, std::wstring(32, L'b')) || !receiver.history().empty()
            || receiver.startTime() || receiver.detailsVisible()) return false;
        return sender.sendReport(target, token) && receiver.history() == expected
            && receiver.startTime() == sender.startTime() && receiver.detailsVisible()
            && !IsWindowVisible(target);
    }

    int run()
    {
        Native::Window window(GetModuleHandleW(nullptr));
        window.setCopyHandlerForTest([](const std::wstring& text) { copied = text; });
        const auto hwnd = window.handle();
        if (!hwnd || !SetPropW(hwnd, L"UD.TestWindow", this)) return 3;
        if (!output.empty()) {
            layout.open(output / "layout.json");
            if (!layout) return 4;
            layout << "[";
        }
        // Cancel the first install to avoid querying any real install path.
        const std::wstring path = L"E:\\Program Files\\UltraDesktop";
        Native::Selection selection{path};
        if (!schedule(hwnd, {"Install", true, true, true})
            || window.choose(Page::Install, selection) || !passed || !selection.shortcut) return 5;
        if (!schedule(hwnd, {"Legacy", true, false, true})
            || !window.choose(Page::Legacy, selection) || !passed || selection.shortcut) return 6;
        window.hide();
        if (IsWindowVisible(hwnd)) return 9;
        if (!installing(window)) return 10;
        if (!schedule(hwnd, {"Finish", true}) || !window.finish(false, false, true, sampleLog) || !passed) return 11;
        if (!schedule(hwnd, {"Restart"}) || window.finish(false, true) || !passed) return 12;
        if (!schedule(hwnd, {"Elevated"}) || window.finish(false, false, false) || !passed) return 13;
        if (!schedule(hwnd, {"Legacy", false, false, false, true}) || !window.choose(Page::Legacy, selection)
            || !passed || !failedOperation(window, false)) return 21;
        if (!schedule(hwnd, {"Upgrade"}) || !window.choose(Page::Upgrade, selection)
            || !passed || selection.path != path || selection.shortcut) return 7;
        if (!scrolling(window)) return 22;
        if (!schedule(hwnd, {"Repair", false, false, true})
            || !window.choose(Page::Repair, selection) || !passed || !selection.shortcut) return 8;
        if (!schedule(hwnd, {"Uninstall", false, false, true})
            || !window.choose(Page::Uninstall, selection) || !passed || !selection.purge) return 14;
        if (!window.history().empty() || window.detailsVisible()) return 23;
        const auto tick = GetTickCount64();
        window.begin(tick > 17000 ? tick - 17000 : tick);
        window.progress(L"正在移除程序文件…", 55);
        expected.clear();
        append(window, L"已核对卸载记录");
        append(window, L"已停止无人值守服务");
        append(window, L"已注销登录预览组件");
        append(window, L"正在移除程序文件");
        step = {"UninstallProgress"};
        if (!inspect(hwnd, step.name, 55) || !click(hwnd, DetailsToggle)
            || !inspect(hwnd, "UninstallExpanded", 55, true)) return 24;
        window.hide();
        if (!transferReport(window)) return 26;
        append(window, L"已移除快捷方式和安装记录");
        append(window, L"卸载完成");
        if (!schedule(hwnd, {"UninstalledExpanded"}) || window.finish(true, false, false, sampleLog)
            || !passed) return 15;
        selection.purge = false;
        if (!schedule(hwnd, {"Uninstall", false, false, false, true})
            || !window.choose(Page::Uninstall, selection) || !passed || selection.purge
            || !failedOperation(window, true)) return 25;
        if (!output.empty()) {
            layout << "]\n";
            if (!layout.flush()) return 16;
        }
        return window.handle() == hwnd && !IsWindowVisible(hwnd) ? 0 : 17;
    }
};

int runWorker(const fs::path& output)
{
    wchar_t desktop[128]{};
    DWORD bytes{};
    if (!GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, desktop, sizeof(desktop), &bytes)
        || !std::wstring_view(desktop).starts_with(L"ud-preview-")) return 1;
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
    Preview preview;
    preview.output = output;
    const auto code = preview.run();
    if (code) std::fprintf(stderr, "Window check %d failed on %s\n", code, preview.step.name ? preview.step.name : "init");
    CoUninitialize();
    return code;
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc == 3 && std::wstring_view(argv[1]) == L"--preview") return runWorker(argv[2]);
    if (argc != 1) return 18;
    // No windows on the interactive desktop, even when run directly by CTest.
    const auto name = L"ud-preview-test-" + std::to_wstring(GetCurrentProcessId());
    const auto desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop) return 19;
    int result = 20;
    std::thread worker([&] { if (SetThreadDesktop(desktop)) result = runWorker({}); });
    worker.join();
    CloseDesktop(desktop);
    return result;
}
