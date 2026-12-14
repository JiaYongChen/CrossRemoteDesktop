#include "WindowsDesktopCapture.h"

#ifdef Q_OS_WIN

#include <windows.h>
#include <wtsapi32.h>

namespace {

struct CaptureResources {
    HDC screen = nullptr;
    HDC memory = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ previousBitmap = nullptr;

    ~CaptureResources()
    {
        if (previousBitmap && previousBitmap != HGDI_ERROR) {
            SelectObject(memory, previousBitmap);
        }
        if (bitmap) DeleteObject(bitmap);
        if (memory) DeleteDC(memory);
        if (screen) ReleaseDC(nullptr, screen);
    }
};

}

bool WindowsDesktopCapture::isRemoteSession()
{
    LPWSTR data = nullptr;
    DWORD bytes = 0;
    // WTS 查询当前进程的会话，避免把其他用户的 RDP 连接误认为本会话。
    const bool queried = WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION,
                                                    WTSClientProtocolType, &data, &bytes) != FALSE;
    const bool valid = queried && data && bytes >= sizeof(USHORT);
    const bool remote = valid && *reinterpret_cast<const USHORT*>(data) == 2;
    if (data) WTSFreeMemory(data);
    if (valid) return remote;
    return GetSystemMetrics(SM_REMOTESESSION) != 0;
}

QImage WindowsDesktopCapture::capturePrimaryScreen(QString* error)
{
    if (error) error->clear();
    CaptureResources resources;
    resources.screen = GetDC(nullptr);
    const int width = GetSystemMetrics(SM_CXSCREEN);
    const int height = GetSystemMetrics(SM_CYSCREEN);
    if (!resources.screen || width <= 0 || height <= 0) {
        if (error) *error = QStringLiteral("当前 Windows 会话没有可捕获的主屏幕");
        return {};
    }

    resources.memory = CreateCompatibleDC(resources.screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    resources.bitmap = CreateDIBSection(resources.screen, &info, DIB_RGB_COLORS,
                                        &pixels, nullptr, 0);
    if (!resources.memory || !resources.bitmap || !pixels) {
        if (error) *error = QStringLiteral("创建 Windows 会话捕获缓冲区失败");
        return {};
    }
    resources.previousBitmap = SelectObject(resources.memory, resources.bitmap);
    if (!resources.previousBitmap || resources.previousBitmap == HGDI_ERROR
        || !BitBlt(resources.memory, 0, 0, width, height, resources.screen, 0, 0,
                   SRCCOPY | CAPTUREBLT) || !GdiFlush()) {
        if (error) *error = QStringLiteral("捕获当前 Windows 会话失败，系统错误：%1").arg(GetLastError());
        return {};
    }

    // 转换同时复制 DIB 并固定不透明通道，避免保留 GDI 的未定义高字节，
    // 以及编码线程在 GDI 资源释放后访问失效内存。
    return QImage(static_cast<const uchar*>(pixels), width, height, QImage::Format_ARGB32)
        .convertToFormat(QImage::Format_RGB32);
}

#endif
