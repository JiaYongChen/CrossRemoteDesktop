#include "Window.h"

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <exception>
#include <string>
#include <thread>

#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include "installer/InstallPath.h"
#include "Error.h"

#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace Native {
namespace {
enum : int { Label = 101, Path, Browse, Hint, Option, Meter, Percent, Rule,
             DetailsToggle, DetailsText, CopyAll, Elapsed, OpenLog };
constexpr UINT_PTR Clock = 124;
constexpr UINT Updates = WM_APP + 17;
constexpr ULONG_PTR ReportTag = 0x55445452;
constexpr size_t MaxReportChars = 256 * 1024;

const wchar_t* verb(Page page)
{
    switch (page) {
    case Page::Upgrade: return L"升级";
    case Page::Repair: return L"修复";
    case Page::Uninstall: return L"卸载";
    default: return L"安装";
    }
}

bool editable(Page page)
{
    return page == Page::Install || page == Page::Legacy;
}

void setText(HWND parent, int id, const wchar_t* text)
{
    SetDlgItemTextW(parent, id, text);
}

void drawLink(const DRAWITEMSTRUCT& item, HFONT font, bool open)
{
    const auto dc = item.hDC;
    const auto saved = SaveDC(dc);
    const auto px = [&](int n) { return MulDiv(n, GetDpiForWindow(item.hwndItem), 96); };
    FillRect(dc, &item.rcItem, GetSysColorBrush(COLOR_BTNFACE));
    const auto color = GetSysColor(item.itemState & ODS_SELECTED ? COLOR_BTNTEXT : COLOR_HOTLIGHT);
    SetTextColor(dc, color);
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, font);
    RECT box = item.rcItem;
    if (item.CtlID == DetailsToggle) {
        const int mid = (box.bottom + box.top) / 2;
        const int dy = px(2) * (open ? -1 : 1);
        SelectObject(dc, GetStockObject(DC_PEN));
        SetDCPenColor(dc, color);
        MoveToEx(dc, px(2), mid - dy, nullptr);
        LineTo(dc, px(6), mid + dy);
        LineTo(dc, px(10), mid - dy);
        box.left += px(16);
    }
    wchar_t text[48]{};
    GetWindowTextW(item.hwndItem, text, 48);
    DrawTextW(dc, text, -1, &box, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX |
              (item.CtlID == DetailsToggle ? DT_LEFT : DT_RIGHT));
    if ((item.itemState & (ODS_FOCUS | ODS_NOFOCUSRECT)) == ODS_FOCUS) DrawFocusRect(dc, &item.rcItem);
    RestoreDC(dc, saved);
}

std::wstring readPath(HWND parent)
{
    const auto field = GetDlgItem(parent, Path);
    const int length = GetWindowTextLengthW(field);
    // Reject an overlong paste as a whole, without accepting a truncated prefix.
    if (length <= 0 || length > 201) return {};
    std::wstring path(static_cast<size_t>(length) + 1, L'\0');
    if (GetWindowTextW(field, path.data(), length + 1) != length) return {};
    path.resize(static_cast<size_t>(length));
    if (path.size() > 3 && path.back() == L'\\') path.pop_back();
    return path;
}

void setIcon(HWND hwnd, HINSTANCE instance, UINT dpi)
{
    for (const auto size : {ICON_SMALL, ICON_BIG}) {
        const auto pixels = GetSystemMetricsForDpi(size == ICON_SMALL ? SM_CXSMICON : SM_CXICON, dpi);
        const auto icon = LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON, pixels, pixels, LR_SHARED);
        SendMessageW(hwnd, WM_SETICON, size, reinterpret_cast<LPARAM>(icon));
    }
}
} // namespace

Window::Window(HINSTANCE instance, Page initial) : page(initial)
{
    previousDpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const INITCOMMONCONTROLSEX common{sizeof(common), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&common);
    // An empty modeless dialog supplies native Tab, Enter and Escape behavior.
    // Its handle stays alive for the entire maintenance transaction.
    struct alignas(DWORD) Template {
        DLGTEMPLATE item;
        WORD menu, windowClass, title;
    } layoutTemplate{};
    layoutTemplate.item.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_CENTER;
    layoutTemplate.item.dwExtendedStyle = WS_EX_APPWINDOW;
    dialog = CreateDialogIndirectParamW(instance, &layoutTemplate.item, nullptr, dispatch,
                                        reinterpret_cast<LPARAM>(this));
    if (!dialog) return;
    const auto title = std::wstring(verb(page)) + L"极域桌面";
    SetWindowTextW(dialog, title.c_str());
    SetDialogDpiChangeBehavior(dialog, DDC_DISABLE_ALL, DDC_DISABLE_ALL);
    const auto add = [&](int id, const wchar_t* type, const wchar_t* label, DWORD style, DWORD ex = 0) {
        return CreateWindowExW(ex, type, label, WS_CHILD | style, 0, 0, 1, 1, dialog,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
    };
    if (!add(Label, L"STATIC", L"", SS_NOPREFIX | SS_ENDELLIPSIS)
        || !add(Path, L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE)
        || !add(Browse, L"BUTTON", L"浏览…", WS_TABSTOP | BS_PUSHBUTTON)
        || !add(Hint, L"STATIC", L"", SS_NOPREFIX)
        || !add(Option, L"BUTTON", L"", WS_TABSTOP | BS_AUTOCHECKBOX)
        || !add(Meter, PROGRESS_CLASSW, L"", PBS_SMOOTH)
        || !add(Percent, L"STATIC", L"", SS_RIGHT)
        || !add(DetailsToggle, L"BUTTON", L"显示详细信息", WS_TABSTOP | BS_OWNERDRAW)
        || !add(CopyAll, L"BUTTON", L"复制全部", WS_TABSTOP | BS_OWNERDRAW)
        || !add(DetailsText, L"EDIT", L"", WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL
                | ES_NOHIDESEL | WS_VSCROLL, WS_EX_CLIENTEDGE)
        || !add(Elapsed, L"STATIC", L"", SS_RIGHT | SS_NOPREFIX)
        || !add(OpenLog, L"BUTTON", L"打开日志", WS_TABSTOP | BS_PUSHBUTTON)
        || !add(Rule, L"STATIC", L"", SS_ETCHEDHORZ)
        || !add(IDOK, L"BUTTON", L"", WS_TABSTOP | BS_DEFPUSHBUTTON)
        || !add(IDCANCEL, L"BUTTON", L"取消", WS_TABSTOP | BS_PUSHBUTTON)) {
        DestroyWindow(dialog);
        dialog = nullptr;
    }
}

Window::~Window()
{
    if (dialog) DestroyWindow(dialog);
    if (normal) DeleteObject(normal);
    if (bold) DeleteObject(bold);
    if (previousDpi) SetThreadDpiAwarenessContext(previousDpi);
}

void Window::layout(UINT dpi, const RECT* suggested)
{
    const auto px = [dpi](int n) { return MulDiv(n, static_cast<int>(dpi), 96); };
    const bool options = stage == Stage::Options;
    const bool running = stage == Stage::Progress;
    const bool remove = page == Page::Uninstall;
    const bool browseVisible = options && editable(page);
    const bool hasHint = GetWindowTextLengthW(GetDlgItem(dialog, Hint)) > 0;
    const int width = 448;
    const bool done = stage == Stage::Finish;
    const bool details = !options && expanded;
    const int row = running ? 78 : (launch || hasHint ? 73 : 43);
    const int logTop = row + 30;
    const int logHeight = 186;
    const int timeRow = details ? logTop + logHeight + 7 : row;
    const int footer = options ? (remove ? 102 : 130) : timeRow + 35;
    const int height = running ? footer : footer + 53;

    RECT window{0, 0, px(width), px(height)};
    AdjustWindowRectExForDpi(&window, static_cast<DWORD>(GetWindowLongPtrW(dialog, GWL_STYLE)), FALSE,
                             static_cast<DWORD>(GetWindowLongPtrW(dialog, GWL_EXSTYLE)), dpi);
    const int w = window.right - window.left, h = window.bottom - window.top;
    RECT old{};
    GetWindowRect(dialog, &old);
    int x = old.left, y = old.top;
    if (suggested) {
        x = suggested->left;
        y = suggested->top;
    } else if (!IsWindowVisible(dialog)) {
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        GetMonitorInfoW(MonitorFromWindow(dialog, MONITOR_DEFAULTTOPRIMARY), &monitor);
        x = (monitor.rcWork.left + monitor.rcWork.right - w) / 2;
        y = (monitor.rcWork.top + monitor.rcWork.bottom - h) / 2;
    }
    MONITORINFO screen{};
    screen.cbSize = sizeof(screen);
    if (GetMonitorInfoW(MonitorFromWindow(dialog, MONITOR_DEFAULTTONEAREST), &screen))
        y = std::max<int>(screen.rcWork.top, std::min<int>(y, screen.rcWork.bottom - h));
    SetWindowPos(dialog, nullptr, x, y, w, h, SWP_NOACTIVATE | SWP_NOZORDER);
    setIcon(dialog, reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(dialog, GWLP_HINSTANCE)), dpi);

    const auto font = [&](int weight) {
        return CreateFontW(-px(13), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    };
    HFONT body = font(FW_NORMAL), heading = font(FW_SEMIBOLD);
    const auto place = [&](int id, bool visible, int left, int top, int cx, int cy) {
        const auto control = GetDlgItem(dialog, id);
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(id == Label ? heading : body), FALSE);
        SetWindowPos(control, nullptr, px(left), px(top), px(cx), px(cy),
            SWP_NOACTIVATE | SWP_NOZORDER | (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    };
    place(Label, true, 18, running ? 21 : 16, running ? 354 : 412, 22);
    place(Path, options && !remove, 18, 42, browseVisible ? 326 : 412, 25);
    place(Browse, browseVisible, 352, 42, 78, 25);
    place(Hint, !running && hasHint, 18, !options ? 46 : remove ? 71 : 76, 416, 22);
    place(Option, options || launch, 18, !options ? 44 : remove ? 43 : 100, 412, 21);
    place(Meter, running, 18, 52, 412, 18);
    place(Percent, running, 378, 21, 52, 22);
    place(DetailsToggle, !options, 18, row, 112, 24);
    place(CopyAll, details, 354, row, 76, 24);
    place(DetailsText, details, 18, logTop, 412, logHeight);
    place(Elapsed, !options, 250, timeRow + 3, 180, 21);
    place(OpenLog, done && !logFile.empty(), 18, footer + 13, 90, 27);
    place(Rule, !running, 0, footer, width, 2);
    place(IDOK, !running, options ? 258 : 348, footer + 13, 82, 27);
    place(IDCANCEL, options, 348, footer + 13, 82, 27);
    if (normal) DeleteObject(normal);
    if (bold) DeleteObject(bold);
    normal = body;
    bold = heading;
    SendDlgItemMessageW(dialog, Path, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(px(4), px(4)));
    SendDlgItemMessageW(dialog, DetailsText, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(px(5), px(5)));
}

void Window::show(HWND focus)
{
    const bool running = stage == Stage::Progress;
    EnableMenuItem(GetSystemMenu(dialog, FALSE), SC_CLOSE, MF_BYCOMMAND | (running ? MF_GRAYED : MF_ENABLED));
    layout(GetDpiForWindow(dialog));
    // A launcher may have supplied SW_HIDE for the process's first show.
    // Interactive pages need a visible window before entering a modal loop.
    if (!IsWindowVisible(dialog)) SetWindowPos(dialog, HWND_TOP, 0, 0, 0, 0, SWP_SHOWWINDOW | SWP_NOSIZE | SWP_NOMOVE);
    if (focus) {
        const auto id = GetDlgCtrlID(focus);
        SendMessageW(dialog, DM_SETDEFID, id == IDCANCEL ? IDCANCEL : IDOK, 0);
        SendMessageW(dialog, WM_NEXTDLGCTL, reinterpret_cast<WPARAM>(focus), TRUE);
    } else {
        SetFocus(dialog);
    }
    RedrawWindow(dialog, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void Window::hide()
{
    if (dialog) ShowWindow(dialog, SW_HIDE);
}

bool Window::choose(Page next, Selection& selection)
{
    if (!dialog) return false;
    stopClock();
    started = elapsed = 0;
    expanded = false;
    lines.clear();
    logFile.clear();
    setText(dialog, DetailsToggle, L"显示详细信息");
    setText(dialog, DetailsText, L"");
    page = next;
    stage = Stage::Options;
    launch = false;
    pending = selection;
    const bool remove = page == Page::Uninstall;
    const auto title = std::wstring(verb(page)) + L"极域桌面";
    SetWindowTextW(dialog, title.c_str());
    setText(dialog, Label, remove ? L"确定要卸载极域桌面吗？" :
                          editable(page) ? L"选择主程序安装目录" : L"当前安装目录");
    setText(dialog, Path, pending.path.c_str());
    SendDlgItemMessageW(dialog, Path, EM_SETREADONLY, !editable(page), 0);
    const wchar_t* hint = L"将沿用当前目录，并保留设备身份、授权和个人数据。";
    if (page == Page::Install) hint = L"请选择本地磁盘上的安装目录。若目录不存在，安装程序会自动创建。";
    if (page == Page::Legacy) hint = L"检测到旧版本，安装时将自动卸载并保留个人数据。";
    if (remove) hint = L"勾选后将永久删除当前账户的设置、连接历史、识别码和日志。";
    setText(dialog, Hint, hint);
    setText(dialog, Option, remove ? L"同时删除个人数据" : L"创建桌面快捷方式");
    CheckDlgButton(dialog, Option, (remove ? pending.purge : pending.shortcut) ? BST_CHECKED : BST_UNCHECKED);
    setText(dialog, IDOK, verb(page));
    show(GetDlgItem(dialog, editable(page) ? Path : remove ? IDCANCEL : IDOK));
    if (!wait()) {
        hide();
        return false;
    }
    selection = pending;
    return true;
}

bool Window::confirm()
{
    if (stage != Stage::Options) return true;
    if (page == Page::Uninstall) {
        pending.purge = IsDlgButtonChecked(dialog, Option) == BST_CHECKED;
        return true;
    }
    if (editable(page)) {
        auto path = readPath(dialog);
        // The verified legacy install may still occupy the destination.
        // The elevated maintenance step rechecks it before making changes.
        InstallPath::Issue issue{};
        if (!InstallPath::validPath(path)) issue = {L"INVALID_PATH", {}, ERROR_INVALID_NAME};
        else if (page == Page::Install || !InstallPath::same(path, pending.path))
            issue = InstallPath::check(path);
        if (issue) {
            auto message = InstallerDiagnostics::reasonText(issue.reason);
            if (InstallerDiagnostics::validPath(issue.path)) message += L"\r\n受阻路径　" + issue.path;
            if (issue.code) message += L"\r\n错误码　" + std::to_wstring(issue.code);
            const auto suggestion = InstallPath::alternative(path);
            if (!suggestion.empty()) message += L"\r\n建议目录　" + suggestion;
            MessageBoxW(dialog, message.c_str(), L"安装目录预检失败", MB_ICONWARNING | MB_OK);
            SetFocus(GetDlgItem(dialog, Path));
            return false;
        }
        pending.path = path;
    }
    pending.shortcut = IsDlgButtonChecked(dialog, Option) == BST_CHECKED;
    return true;
}

void Window::browse()
{
    using Microsoft::WRL::ComPtr;
    const auto status = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(status)) return;
    {
        ComPtr<IFileOpenDialog> picker;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&picker)))) {
            picker->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_DONTADDTORECENT | FOS_NOCHANGEDIR);
            picker->SetTitle(L"选择主程序安装目录");
            auto path = readPath(dialog);
            ComPtr<IShellItem> parent;
            if (InstallPath::validPath(path) && GetDriveTypeW(path.substr(0, 3).c_str()) == DRIVE_FIXED
                && SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&parent))))
                picker->SetFolder(parent.Get());
            ComPtr<IShellItem> chosen;
            PWSTR selected{};
            if (SUCCEEDED(picker->Show(dialog)) && SUCCEEDED(picker->GetResult(&chosen))
                && SUCCEEDED(chosen->GetDisplayName(SIGDN_FILESYSPATH, &selected))) {
                setText(dialog, Path, selected);
                CoTaskMemFree(selected);
            }
        }
    }
    CoUninitialize();
}

void Window::begin(ULONGLONG start)
{
    if (!dialog || timing) return;
    started = start;
    timing = true;
    updateClock();
    SetTimer(dialog, Clock, 1000, nullptr);
}

void Window::updateClock()
{
    if (timing) {
        const auto now = GetTickCount64();
        elapsed = now >= started ? now - started : 0;
    }
    const auto seconds = elapsed / 1000;
    wchar_t value[48]{};
    swprintf_s(value, L"总用时  %02llu:%02llu:%02llu", seconds / 3600, seconds / 60 % 60, seconds % 60);
    setText(dialog, Elapsed, value);
}

void Window::stopClock()
{
    if (timing) {
        KillTimer(dialog, Clock);
        updateClock();
        timing = false;
    }
}

void Window::resume(ULONGLONG start, const std::wstring& text, bool showExpanded)
{
    lines = text;
    expanded = showExpanded;
    setText(dialog, DetailsToggle, expanded ? L"收起详细信息" : L"显示详细信息");
    begin(start);
}

// The elevated process shows its own live progress. Only the final display
// text goes back to the initiating desktop, never commands or a log path.
void Window::expectReport(DWORD pid, const std::wstring& token)
{
    reportPid = pid;
    reportToken = token;
}

bool Window::sendReport(HWND receiver, const std::wstring& token) const
{
    if (!receiver || !dialog || token.size() != 32 || lines.size() > MaxReportChars - 64) return false;
    auto body = token + (expanded ? L"1" : L"0") + std::to_wstring(started) + L"\n" + lines;
    COPYDATASTRUCT packet{ReportTag, static_cast<DWORD>(body.size() * sizeof(wchar_t)), body.data()};
    DWORD_PTR acknowledged{};
    return SendMessageTimeoutW(receiver, WM_COPYDATA, reinterpret_cast<WPARAM>(dialog),
                              reinterpret_cast<LPARAM>(&packet), SMTO_ABORTIFHUNG | SMTO_BLOCK,
                              1500, &acknowledged) && acknowledged;
}

bool Window::receiveReport(HWND sender, const COPYDATASTRUCT& packet)
{
    DWORD pid{};
    if (!reportPid || reportToken.size() != 32 || !sender || !GetWindowThreadProcessId(sender, &pid)
        || pid != reportPid || packet.dwData != ReportTag || !packet.lpData
        || packet.cbData % sizeof(wchar_t) || packet.cbData > MaxReportChars * sizeof(wchar_t)) return false;
    const std::wstring body(static_cast<const wchar_t*>(packet.lpData), packet.cbData / sizeof(wchar_t));
    if (body.size() < 36 || !body.starts_with(reportToken) || (body[32] != L'0' && body[32] != L'1')
        || body.find(L'\0') != body.npos) return false;
    const auto end = body.find(L'\n', 33);
    if (end == body.npos || end <= 33 || end > 52 || body.find_first_not_of(L"0123456789", 33) != end)
        return false;
    const auto start = std::stoull(body.substr(33, end - 33));
    if (start > GetTickCount64()) return false;
    expectReport(0, {});
    resume(start, body.substr(end + 1), body[32] == L'1');
    return true;
}

void Window::showDetails(bool open)
{
    expanded = open;
    setText(dialog, DetailsToggle, expanded ? L"收起详细信息" : L"显示详细信息");
    layout(GetDpiForWindow(dialog));
    if (expanded) renderLines();
    InvalidateRect(dialog, nullptr, TRUE);
}

void Window::renderLines()
{
    const auto edit = GetDlgItem(dialog, DetailsText);
    DWORD beginSelection{}, endSelection{};
    SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&beginSelection),
                 reinterpret_cast<LPARAM>(&endSelection));
    SCROLLINFO scroll{};
    scroll.cbSize = sizeof(scroll);
    scroll.fMask = SIF_ALL;
    const bool atEnd = !GetScrollInfo(edit, SB_VERT, &scroll) || !scroll.nPage
        || !(GetWindowLongPtrW(edit, GWL_STYLE) & WS_VSCROLL)
        || scroll.nPos + static_cast<int>(scroll.nPage) > scroll.nMax;
    const auto first = SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0);
    SendMessageW(edit, WM_SETREDRAW, FALSE, 0);
    SetWindowTextW(edit, lines.c_str());
    if (atEnd && beginSelection == endSelection) {
        SendMessageW(edit, EM_SETSEL, lines.size(), lines.size());
        SendMessageW(edit, EM_LINESCROLL, 0, SendMessageW(edit, EM_GETLINECOUNT, 0, 0));
    } else {
        SendMessageW(edit, EM_SETSEL, beginSelection, endSelection);
        SendMessageW(edit, EM_LINESCROLL, 0, first - SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0));
    }
    SendMessageW(edit, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(edit, nullptr, TRUE);
}

void Window::copyAll()
{
#ifdef UD_WINDOW_TEST
    if (copyHandler) copyHandler(lines);
#else
    const auto bytes = (lines.size() + 1) * sizeof(wchar_t);
    const auto block = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (block) {
        if (const auto data = GlobalLock(block)) {
            std::memcpy(data, lines.c_str(), bytes);
            GlobalUnlock(block);
            if (OpenClipboard(dialog)) {
                const bool ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, block);
                CloseClipboard();
                if (ok) return;
            }
        }
        GlobalFree(block);
    }
    MessageBoxW(dialog, L"无法复制详细信息，请稍后再试。", L"极域桌面", MB_ICONWARNING);
#endif
}

void Window::openLog()
{
    if (logFile.empty() || !logFile.ends_with(L".log") || logFile.find(L'"') != logFile.npos) return;
    const auto system = InstallPath::knownFolder(CSIDL_SYSTEM);
    const auto editor = system + L"\\notepad.exe";
    const auto args = L"\"" + logFile + L"\"";
    if (system.empty() || reinterpret_cast<INT_PTR>(ShellExecuteW(dialog, L"open", editor.c_str(),
            args.c_str(), system.c_str(), SW_SHOWNORMAL)) <= 32)
        MessageBoxW(dialog, logFile.c_str(), L"请手动打开日志", MB_ICONINFORMATION);
}

// The UI owns all control handles. Only a wakeup (no pointers) travels
// through the window message queue, including while another dialog is open.
void Window::post(const std::wstring& text, int percent)
{
    std::lock_guard lock(guard);
    queue.push_back({text, percent});
    if (queue.size() == 1) PostMessageW(dialog, Updates, 0, 0);
}

void Window::drain()
{
    std::vector<Update> batch;
    {
        std::lock_guard lock(guard);
        batch.swap(queue);
    }
    std::wstring entries;
    for (const auto& change : batch) {
        if (change.percent < 0) {
            if (!entries.empty()) entries += L"\r\n";
            entries += change.text;
        } else progress(change.text, change.percent);
    }
    if (!entries.empty()) detail(entries);
}

DWORD Window::perform(const std::function<DWORD()>& action)
{
    if (!dialog) return action();
    begin();
    DWORD result{};
    std::exception_ptr failure;
    std::thread task([&] {
        const auto status = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        try {
            if (FAILED(status)) throw Error{ERROR_INSTALL_FAILURE, L"无法初始化安装线程。"};
            result = action();
        } catch (...) { failure = std::current_exception(); }
        if (SUCCEEDED(status)) CoUninitialize();
    });
    const HANDLE thread = task.native_handle();
    while (MsgWaitForMultipleObjectsEx(1, &thread, INFINITE, QS_ALLINPUT,
                                      MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + 1) {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) continue;
            if (!IsDialogMessageW(dialog, &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
    }
    task.join();
    drain();
    if (failure) std::rethrow_exception(failure);
    return result;
}

void Window::detail(const std::wstring& line)
{
    if (!dialog || line.empty()) return;
    if (GetCurrentThreadId() != owner) return post(line, -1);
    if (!lines.empty()) lines += L"\r\n";
    lines += line;
    if (expanded && stage != Stage::Options) renderLines();
}

void Window::progress(const std::wstring& text, int percent)
{
    if (!dialog) return;
    const auto value = std::clamp(percent, 0, 100);
    if (GetCurrentThreadId() != owner) return post(text, value);
    begin();
    const auto number = std::to_wstring(value) + L"%";
    setText(dialog, Label, text.c_str());
    setText(dialog, Percent, number.c_str());
    if (stage != Stage::Progress) {
        stage = Stage::Progress;
        launch = false;
        show(nullptr);
        if (expanded) renderLines();
    } else if (!IsWindowVisible(dialog)) {
        ShowWindow(dialog, SW_SHOW);
    }
    // A themed progress bar animates increases on a timer. Commit the
    // displayed value now, before the next synchronous installation step.
    if (value < 100) SendDlgItemMessageW(dialog, Meter, PBM_SETPOS, value + 1, 0);
    SendDlgItemMessageW(dialog, Meter, PBM_SETPOS, value, 0);
    UpdateWindow(dialog);
}

bool Window::finish(bool uninstall, bool reboot, bool canLaunch, const std::wstring& logPath)
{
    if (!dialog) return false;
    stopClock();
    updateClock();
    logFile = logPath;
    stage = Stage::Finish;
    launch = !uninstall && !reboot && canLaunch;
    if (uninstall) page = Page::Uninstall;
    const auto title = std::wstring(verb(page)) + L"极域桌面";
    const auto message = std::wstring(verb(page)) + L"完成";
    SetWindowTextW(dialog, title.c_str());
    setText(dialog, Label, message.c_str());
    setText(dialog, Hint, reboot ? L"请重新启动电脑以完成更改。" : L"");
    setText(dialog, Option, L"立即启动极域桌面");
    CheckDlgButton(dialog, Option, launch ? BST_CHECKED : BST_UNCHECKED);
    setText(dialog, IDOK, L"完成");
    show(GetDlgItem(dialog, IDOK));
    if (expanded) renderLines();
    const bool start = wait() && launch && IsDlgButtonChecked(dialog, Option) == BST_CHECKED;
    hide();
    return start;
}

void Window::failure(const std::wstring& logPath)
{
    if (!dialog) return;
    stopClock();
    updateClock();
    stage = Stage::Finish;
    launch = false;
    logFile = logPath;
    expanded = true;
    setText(dialog, DetailsToggle, L"收起详细信息");
    setText(dialog, Label, (std::wstring(verb(page)) + L"未完成").c_str());
    setText(dialog, Hint, L"");
    setText(dialog, IDOK, L"关闭");
    show(GetDlgItem(dialog, IDOK));
    renderLines();
    wait();
    hide();
}

bool Window::wait()
{
    waiting = true;
    accepted = false;
    MSG msg{};
    while (waiting) {
        const auto result = GetMessageW(&msg, nullptr, 0, 0);
        if (result <= 0) {
            waiting = false;
            if (!result) PostQuitMessage(static_cast<int>(msg.wParam));
            return false;
        }
        if (!IsDialogMessageW(dialog, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return accepted;
}

INT_PTR CALLBACK Window::dispatch(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_INITDIALOG) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, lp);
        return FALSE;
    }
    const auto self = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self) return FALSE;
    try {
        switch (msg) {
        case WM_CTLCOLORSTATIC:
            if (reinterpret_cast<HWND>(lp) == GetDlgItem(hwnd, Elapsed)) {
                const auto dc = reinterpret_cast<HDC>(wp);
                HIGHCONTRASTW contrast{};
                contrast.cbSize = sizeof(contrast);
                if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0)
                    && !(contrast.dwFlags & HCF_HIGHCONTRASTON) && GetRValue(GetSysColor(COLOR_BTNFACE)) > 200)
                    SetTextColor(dc, RGB(70, 70, 70));
                SetBkColor(dc, GetSysColor(COLOR_BTNFACE));
                return reinterpret_cast<INT_PTR>(GetSysColorBrush(COLOR_BTNFACE));
            }
            return FALSE;
        case WM_COPYDATA:
            if (!lp || !self->receiveReport(reinterpret_cast<HWND>(wp),
                                           *reinterpret_cast<const COPYDATASTRUCT*>(lp))) return FALSE;
            SetWindowLongPtrW(hwnd, DWLP_MSGRESULT, TRUE);
            return TRUE;
        case Updates:
            self->drain();
            return TRUE;
        case WM_TIMER:
            if (wp != Clock) return FALSE;
            if (self->timing) self->updateClock();
            return TRUE;
        case WM_DRAWITEM:
            if ((wp != DetailsToggle && wp != CopyAll) || !lp) return FALSE;
            drawLink(*reinterpret_cast<const DRAWITEMSTRUCT*>(lp), self->normal, self->expanded);
            return TRUE;
        case WM_DPICHANGED:
            if (self->dialog) self->layout(HIWORD(wp), reinterpret_cast<const RECT*>(lp));
            return TRUE;
        case WM_CLOSE:
            if (self->waiting) self->waiting = false;
            return TRUE;
        case WM_COMMAND:
            if (self->stage != Stage::Options && HIWORD(wp) == BN_CLICKED) {
                if (LOWORD(wp) == DetailsToggle) {
                    self->showDetails(!self->expanded);
                    return TRUE;
                }
                if (LOWORD(wp) == CopyAll && self->expanded) {
                    self->copyAll();
                    return TRUE;
                }
                if (LOWORD(wp) == OpenLog && self->stage == Stage::Finish) {
                    self->openLog();
                    return TRUE;
                }
            }
            if (!self->waiting) return TRUE;
            switch (LOWORD(wp)) {
            case Browse:
                if (self->stage == Stage::Options && editable(self->page)) self->browse();
                return TRUE;
            case IDOK:
                if (!self->confirm()) return TRUE;
                self->accepted = true;
                self->waiting = false;
                return TRUE;
            case IDCANCEL:
                self->waiting = false;
                return TRUE;
            }
            break;
        }
    } catch (...) {
        self->waiting = false;
        self->accepted = false;
        return TRUE;
    }
    return FALSE;
}

} // namespace Native
