#pragma once

#include <algorithm>

#include "SignInFrame.h"

namespace Unattended {

// 只能由处于登录/解锁使用场景的凭据提供程序调用。只请求当前宿主窗口自行绘制
// 客户区，既不复制屏幕，也不枚举子控件、读取控件文本或转发输入。
class SignInWindow {
    DWORD idleSince{};
    bool enabled = false;

    [[nodiscard]] bool eligible(HWND window, const RECT& size) {
        LASTINPUTINFO input{sizeof(input)};
        // 本次登录界面一旦有本地操作便停止预览，不尝试识别按键或表单内容。
        if (!enabled || !GetLastInputInfo(&input) || input.dwTime != idleSince) {
            enabled = false;
            return false;
        }
        DWORD pid{}, affinity{};
        POINT origin{};
        RECT client{};
        if (!window || GetForegroundWindow() != window || GetAncestor(window, GA_ROOTOWNER) != window
            || GetWindowThreadProcessId(window, &pid) != GetCurrentThreadId() || pid != GetCurrentProcessId()
            || !IsWindowVisible(window) || IsIconic(window) || !IsWindowEnabled(window)
            || !GetWindowDisplayAffinity(window, &affinity) || affinity != WDA_NONE
            || !GetClientRect(window, &client) || !EqualRect(&client, &size)
            || !ClientToScreen(window, &origin) || origin.x || origin.y) return false;
        HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        if (!desktop) return false;
        wchar_t name[64]{};
        DWORD bytes{};
        const bool ok = GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &bytes)
            && !_wcsicmp(name, L"Winlogon");
        CloseDesktop(desktop);
        return ok;
    }

    [[nodiscard]] bool draw(SignInFrame& frame) {
        HWND window = GetForegroundWindow();
        const int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
        const RECT size{0, 0, w, h};
        if (w < 320 || h < 200 || w > 16384 || h > 16384 || !eligible(window, size)) return false;
        const int scale = (std::max)({1, (w + SignInFrame::MaxWidth - 1) / SignInFrame::MaxWidth,
                                       (h + SignInFrame::MaxHeight - 1) / SignInFrame::MaxHeight});
        frame.width = w / scale;
        frame.height = h / scale;
        if (frame.width < 64 || frame.height < 64) return false;
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = frame.width;
        info.bmiHeader.biHeight = -frame.height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        HDC dc = CreateCompatibleDC(nullptr);
        if (!dc) return false;
        void* bits{};
        HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = bitmap ? SelectObject(dc, bitmap) : nullptr;
        bool valid = false;
        if (old && old != HGDI_ERROR && bits) {
            const auto length = frame.width * frame.height * sizeof(DWORD);
            ZeroMemory(bits, length);
            // WM_PRINTCLIENT 必须由窗口显式处理。仅请求父窗口，不包含子窗口或其他提示。
            if (SetMapMode(dc, MM_ANISOTROPIC) && SetWindowExtEx(dc, w, h, nullptr)
                && SetViewportExtEx(dc, frame.width, frame.height, nullptr)) {
                SendMessageW(window, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT | PRF_CHECKVISIBLE);
                if (GdiFlush() && eligible(window, size)) {
                    CopyMemory(frame.pixels, bits, length);
                    valid = frame.usable();
                }
            }
            SecureZeroMemory(bits, length);
            SelectObject(dc, old);
        }
        if (bitmap) DeleteObject(bitmap);
        DeleteDC(dc);
        return valid;
    }
public:
    void begin() {
        LASTINPUTINFO input{sizeof(input)};
        enabled = GetLastInputInfo(&input) != FALSE;
        idleSince = input.dwTime;
    }
    void end() { enabled = false; }
    void publish(std::uint64_t token) {
        SignInSection section;
        if (!section.open(token)) return;
        const bool valid = draw(*section.frame);
        if (!valid) SecureZeroMemory(section.frame->pixels, sizeof(section.frame->pixels));
        InterlockedExchange(&section.frame->ready, valid ? 1 : -1);
    }
};

}
