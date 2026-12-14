#pragma once

#include <QtCore/QString>
#include <QtCore/QtGlobal>
#include <QtGui/QImage>

#ifdef Q_OS_WIN
namespace WindowsDesktopCapture {

[[nodiscard]] bool isRemoteSession();

// 从调用进程当前所属的 Windows 会话捕获主屏幕，不缓存显示器设备或几何信息。
[[nodiscard]] QImage capturePrimaryScreen(QString* error = nullptr);

}
#endif
